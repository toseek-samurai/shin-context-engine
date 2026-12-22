#pragma once
#include "shin/observer/local_refresh_stages.h"
#include "local_refresh_recovery.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

namespace shin::observer {
// Stage changes prove forward work; repeated heartbeats do not extend a stall.
// The independent operation cap also bounds a worker cycling through stages.
class LocalRefreshDeadline {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto operation_limit = std::chrono::seconds(180);
    static constexpr auto stage_limit = std::chrono::seconds(60);
    explicit LocalRefreshDeadline(Clock::time_point now = Clock::now())
        : operation_(now + operation_limit), stage_(now + stage_limit) {}
    Clock::time_point operation_deadline() const { return operation_; }
    Clock::time_point next_deadline() const { return std::min(stage_, operation_); }
    bool expired(Clock::time_point now = Clock::now()) const { return now >= std::min(stage_, operation_); }
    bool observe(std::string_view stage, double elapsed_ms, Clock::time_point now = Clock::now()) {
        if (expired(now) || !std::isfinite(elapsed_ms) || elapsed_ms < elapsed_ms_ ||
            elapsed_ms > std::chrono::duration<double, std::milli>(operation_limit).count())
            return false;
        if (!local_refresh_stage(stage)) return false;
        // These labels localize work within one observation. They must not
        // renew its deadline, including when a comparison is retried.
        if (stage.starts_with("observation-")) stage = "observation";
        if (stage != last_stage_) {
            last_stage_ = stage;
            stage_ = std::min(operation_, now + stage_limit);
        }
        elapsed_ms_ = elapsed_ms;
        return true;
    }
private:
    Clock::time_point operation_, stage_;
    std::string last_stage_;
    double elapsed_ms_ = 0;
};

inline unsigned refresh_failure_delay_ms(std::string_view code, unsigned failures) {
    if (const auto* advice = refresh_recovery(code)) {
        const auto delay = advice->kind == RefreshRecovery::Kind::worker ? 5000U : 60000U;
        return std::min(300000U, delay << (std::clamp(failures, 1U, 7U) - 1));
    }
    return std::min(30000U, 1000U << std::min(5U, failures));
}

// A rejected admission has no LocalWatch yet. Keep a short, identity-scoped
// retry timer so registry polls do not repeatedly rebuild the same project.
struct AdmissionRetry {
    using Clock = std::chrono::steady_clock;
    using Identity = std::pair<std::string, std::string>;
    Identity identity;
    std::string code;
    unsigned attempts = 0;
    Clock::time_point due{};

    bool pending(const Identity& current, Clock::time_point now) const {
        return identity == current && now < due;
    }
    unsigned record(const Identity& current, const std::string& error, Clock::time_point now) {
        attempts = identity == current && code == error ? std::min(7U, attempts + 1) : 1U;
        identity = current;
        code = error;
        // Other enrollment errors retain the regular one-second retry floor.
        const auto delay = refresh_recovery(code) ? refresh_failure_delay_ms(code, attempts) : 1000U;
        due = now + std::chrono::milliseconds(delay);
        return delay;
    }
};
} // namespace shin::observer
