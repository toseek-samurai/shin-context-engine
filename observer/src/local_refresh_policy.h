#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace shin::observer {
// Scheduling hints only. A periodic turn still verifies the live worktree.
enum class RefreshCause { enrollment, initial, change, publication, retry, periodic };

struct RefreshIntent {
    using Clock = std::chrono::steady_clock;
    RefreshCause cause = RefreshCause::enrollment;
    bool interactive = false;
    Clock::time_point queued{};
    double storage_ms = 0;
    Clock::time_point write_completed{};

    bool periodic() const { return cause == RefreshCause::periodic && !interactive; }
    bool overdue(Clock::time_point now) const {
        return queued != Clock::time_point{} && now - queued >= std::chrono::seconds(5);
    }
    // Compare the entire due queue. A temporary worker can advance the
    // round-robin cursor past a timer while the primary is occupied.
    bool precedes(const RefreshIntent& other, Clock::time_point now) const {
        if (overdue(now) != other.overdue(now)) return overdue(now);
        if (overdue(now)) return queued < other.queued;
        return !periodic() && other.periodic();
    }
    const char* name() const {
        switch (cause) {
        case RefreshCause::initial: return "initial";
        case RefreshCause::change: return "change";
        case RefreshCause::publication: return "publication";
        case RefreshCause::retry: return "retry";
        case RefreshCause::periodic: return "periodic";
        case RefreshCause::enrollment: return "enrollment";
        }
        return "unknown";
    }
};

// One rolling sample per service. Only spare capacity is throttled. A
// missing or reset counter is unknown, never evidence of a stuck worker.
class RefreshPressure {
public:
    using Clock = RefreshIntent::Clock;
    struct Cpu { std::uint64_t busy, idle; };
    void observe(Cpu sample, Clock::time_point now) {
        percent_.reset();
        if (previous_ && now > at_ && now - at_ <= std::chrono::seconds(5) &&
            sample.busy >= previous_->busy && sample.idle >= previous_->idle) {
            const double busy = static_cast<double>(sample.busy - previous_->busy);
            const double idle = static_cast<double>(sample.idle - previous_->idle);
            if (busy + idle > 0) percent_ = 100.0 * busy / (busy + idle);
        }
        previous_ = sample;
        at_ = now;
    }
    void storage(double ms, Clock::time_point now) {
        // Use the required watch-state write as a latency signal. No probe IO.
        if (ms >= 50) slow_until_ = std::max(slow_until_, now + std::chrono::seconds(5));
    }
    std::optional<double> cpu(Clock::time_point now) const {
        return now - at_ < std::chrono::seconds(3) ? percent_ : std::nullopt;
    }
    std::string_view reason(Clock::time_point now) const {
        if (now < slow_until_) return "storage-latency";
        if (cpu(now).value_or(0) >= 85) return "cpu-load";
        return {};
    }
private:
    std::optional<Cpu> previous_;
    std::optional<double> percent_;
    Clock::time_point at_{}, slow_until_{};
};
} // namespace shin::observer
