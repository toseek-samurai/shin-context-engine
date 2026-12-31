#pragma once
#include "local_refresh_deadline.h"
#include "local_refresh_policy.h"
#include "shin/observer/local_project.h"
#include "shin/observer/local_worker_process.h"
#include <array>

namespace shin::observer {
class LocalTelemetry;

// Reservations are admission estimates. They do not replace any Core
// snapshot, source or publication limit, or terminate an active writer.
struct RefreshCapacity {
    static constexpr std::uint64_t GiB = 1024ULL * 1024 * 1024;
    static constexpr std::uint64_t reservation = 2 * GiB;
    static constexpr std::uint64_t system_reserve = 2 * GiB;
    std::uint64_t total = 0, available = 0;
    unsigned cpus = 0;
    static RefreshCapacity sample();
    std::uint64_t budget() const { return std::min(6 * GiB, total / 4); }
    std::string_view refusal(std::optional<std::uint64_t> running_rss, std::uint64_t peak) const {
        if (cpus < 4) return "cpu-capacity";
        if (!running_rss || !*running_rss || !available || available > total) return "memory-unknown";
        const auto active = std::max({reservation, *running_rss, peak});
        if (active > budget() || reservation > budget() - active) return "memory-budget";
        // Current RSS is already charged against available memory.
        if (available < system_reserve + reservation + (active - *running_rss)) return "memory-headroom";
        return {};
    }
};

struct RefreshRun {
    using Clock = std::chrono::steady_clock;
    explicit RefreshRun(const LocalProjectRequest& input) : request(input) {}
    LocalProjectRequest request;
    Clock::time_point started = Clock::now(), last_progress = started, next_rss_sample = started;
    std::chrono::system_clock::time_point wall_started = std::chrono::system_clock::now();
    LocalRefreshDeadline deadline{started};
    LocalSuspendObservation suspension;
    Json work = Json::object(), phases = Json::object(), rss_peaks = Json::object();
    std::string stage;
    // Scheduling only. A replaced reader's slot is free for other projects.
    std::optional<Clock::time_point> retired_reader_last_used;
    std::optional<DeferredPreload> deferred_preload;
    bool constrained = false;
    std::uint64_t peak = 0;
    double elapsed_ms = 0.0;
    void sample(const LocalWorkerProcess& worker, Clock::time_point now) noexcept;
    bool progress(const LocalWorkerProcess& worker, const Json& frame);
    void record(LocalTelemetry& telemetry, const char* outcome, const std::string& code, const std::string& phase);
private:
    void finish_stage(Clock::time_point now, std::optional<double> measured_ms);
};

// Only the primary process can retain idle checkpoints. A second process
// belongs to a single refresh, including cancellation and failure cleanup.
class LocalRefreshPool {
public:
    using Clock = RefreshRun::Clock;
    struct Slot {
        std::unique_ptr<LocalWorkerProcess> worker;
        std::unique_ptr<RefreshRun> run;
        std::uint64_t generation = 0;
        bool retire = false;
    };
    bool available(const RefreshIntent& intent, bool readers_busy);
    bool primary_idle() const { return !slots_[0].run; }
    bool idle() const { return primary_idle() && !slots_[1].run; }
    bool both_active() const { return slots_[0].run && slots_[1].run; }
    bool retains(std::uint64_t generation) const {
        return slots_[0].worker && slots_[0].generation == generation;
    }
    Slot* try_start(const LocalProjectRequest& request, const fs::path& executable,
                    const RefreshIntent& intent, bool readers_busy);
    Slot* find(const fs::path& root) noexcept;
    const RefreshPressure& pressure(Clock::time_point now);
    void release(Slot& slot, bool discard) noexcept;
    void retire(const fs::path& root) noexcept;
    void wait_sources(std::vector<LocalReadySource>& sources, Clock::time_point& deadline);
    void status(Json& result) const;
    std::optional<std::uint64_t> rss() const;
private:
    std::array<Slot, 2> slots_;
    Clock::time_point reconsider_ = Clock::time_point::max();
    Clock::time_point next_memory_check_{};
    std::uint64_t generation_ = 0, peak_concurrent_ = 0;
    RefreshCapacity capacity_;
    RefreshPressure pressure_;
    Clock::time_point next_background_{};
    std::string_view refusal_;
};
} // namespace shin::observer
