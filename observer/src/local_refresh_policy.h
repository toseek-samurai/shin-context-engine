#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace shin::observer {
inline constexpr auto kReaderDemandLifetime = std::chrono::seconds(30);

enum class ReaderRetry { none, ordinary, automatic };
enum class PreloadSlot { absent, occupied, released };

// A byte mismatch can retire an automatic reader before its change
// notification arrives. A late waiter may also use the slot released at
// this publication, but neither case may displace another project.
inline bool permits_waiting_preload(ReaderRetry retry, PreloadSlot slot, bool room) {
    return slot == PreloadSlot::occupied || (room && (slot == PreloadSlot::released || retry == ReaderRetry::automatic));
}

// A successful read of unchanged sources can finish before publication.
// Keep the hint with that reader only. It cannot request a refresh or
// qualify a replacement, and a status poll cannot extend its lifetime.
class SelectionDemand {
    using Clock = std::chrono::steady_clock;
public:
    void served(Clock::time_point now) { until_ = now + kReaderDemandLifetime; }
    bool recent(Clock::time_point now) const { return now < until_; }
    bool permits_preload(Clock::time_point now, bool constrained, bool busy) const {
        return recent(now) && !constrained && !busy;
    }
private:
    Clock::time_point until_{};
};

// The swap is complete at transfer. The reader can still overlap the
// publisher's qualification, but never gets authority from a stage name.
struct DeferredPreload {
    using Clock = std::chrono::steady_clock;
    SelectionDemand demand;
    Clock::time_point due;
    bool pressure_retry;

    static bool in_window(std::string_view stage) {
        return stage == "source-cache-transfer" || stage == "qualification" ||
               stage.starts_with("qualification-");
    }

    // Complete the last in-flight selection before borrowing its slot.
    static std::optional<DeferredPreload> after_selection(SelectionDemand demand, Clock::time_point now,
                                                          std::string_view stage) {
        if (!in_window(stage) || !demand.recent(now)) return {};
        return DeferredPreload{demand, now, false};
    }

    static std::optional<DeferredPreload> after_pressure(SelectionDemand demand, Clock::time_point now) {
        const auto next = now + std::chrono::seconds(1);
        if (!demand.recent(next)) return {};
        return DeferredPreload{demand, next, true};
    }
    bool available(Clock::time_point now, PreloadSlot slot, bool room) const {
        return now >= due && demand.recent(now) && slot == PreloadSlot::released && room;
    }
    std::string_view trigger(std::string_view stage) const {
        if (!pressure_retry) return "recent-read";
        return stage == "source-cache-transfer" ? "pressure-cleared" : "qualification-retry";
    }
};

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
    Clock::time_point catch_up() const { return queued + std::chrono::seconds(5); }
    bool overdue(Clock::time_point now) const {
        return queued != Clock::time_point{} && now >= catch_up();
    }
    bool can_yield_to_reader(Clock::time_point now) const {
        return periodic() && queued != Clock::time_point{} && !overdue(now);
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

// One rolling sample per service. Pressure limits concurrency, never the
// work to verify. A missing or reset counter is unknown.
class RefreshPressure {
public:
    static constexpr unsigned constrained_workers = 4;
    using Clock = RefreshIntent::Clock;
    struct Cpu { std::uint64_t busy, idle; };
    // Dispatch and in-flight work share a single sampling budget. A first
    // reading after a gap is only a baseline, so allow a second one sooner.
    template<class Read>
    void sample_if_due(Clock::time_point now, Read read) {
        if (now < next_sample_) return;
        next_sample_ = now + std::chrono::seconds(1);
        if (const auto sample = read()) {
            observe(*sample, now);
            if (!cpu(now)) next_sample_ = now + std::chrono::milliseconds(250);
        }
    }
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
    // A new optional job uses current pressure. A missing sample cannot
    // establish recovery from an earlier constrained dispatch.
    std::string_view preload_reason(Clock::time_point now, bool constrained) const {
        if (const auto pressure = reason(now); !pressure.empty()) return pressure;
        if (constrained && !cpu(now)) return "unknown-load";
        return {};
    }
private:
    std::optional<Cpu> previous_;
    std::optional<double> percent_;
    Clock::time_point at_{}, slow_until_{}, next_sample_{};
};
} // namespace shin::observer
