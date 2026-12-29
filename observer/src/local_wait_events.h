#pragma once
#include "shin/observer/io.h"
#include <array>
#include <chrono>
#include <cmath>

namespace shin::observer {

// One clock per connection. A retry can change the reason but cannot
// charge an interval twice. No timer here controls admission or deadlines.
class AdmissionIntervals {
    using Clock = std::chrono::steady_clock;
public:
    enum Cause { qualification, publication, reader, project, capacity, none };
    static constexpr std::array names{"qualification", "publication", "reader", "project", "capacity"};
    static constexpr std::array reader_names{"index_lock", "observation", "source_index", "reply_order",
                                             "notifications", "inventory", "source_check"};
    static_assert(names.size() == none);

    void enter(Cause next, Clock::time_point now) {
        if (next == current_) return;
        if (current_ != none) totals_[current_] += now - since_;
        since_ = now;
        current_ = next;
    }
    Json finish(Clock::time_point now) {
        enter(none, now);
        auto result = Json::object();
        for (std::size_t i = 0; i < names.size(); ++i)
            if (totals_[i] > Clock::duration::zero())
                result[names[i]] = std::chrono::duration<double, std::milli>(totals_[i]).count();
        return result;
    }
private:
    Cause current_ = none;
    Clock::time_point since_{};
    std::array<Clock::duration, none> totals_{};
};

// History and in-memory diagnostics share the same numerical allowlist.
// Worker intervals are nested in execution, separate from admission.
inline Json wait_events(const Json& input) {
    auto result = Json::object();
    if (!input.is_object()) return result;
    const auto keep = [&](const char* key) {
        const auto value = input.find(key);
        if (value == input.end() || !value->is_number()) return;
        const auto ms = value->get<double>();
        if (!std::isfinite(ms) || ms < 0.0005 || ms > 60000) return;
        // Even a full set of timings must fit the 256-byte history field.
        result[key] = ms >= 1000 ? std::round(ms) : std::round(ms * 1000) / 1000;
    };
    for (auto key : AdmissionIntervals::names) keep(key);
    for (auto key : AdmissionIntervals::reader_names) keep(key);
    return result;
}
} // namespace shin::observer
