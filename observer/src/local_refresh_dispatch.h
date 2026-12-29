#pragma once
#include "shin/observer/local_project.h"
#include "local_refresh_policy.h"

namespace shin::observer {
// The coordinator alone changes watch state. Each in-flight operation
// belongs to one canonical root, including its initial qualification.
class LocalRefreshDispatch {
public:
    virtual ~LocalRefreshDispatch() = default;
    virtual bool reader_warming(const fs::path& root) const = 0;
    // A live, undelivered request for the parked reader. Retained demand
    // (including status probes) cannot advance an interrupted observation.
    virtual bool selection_waiting(const fs::path& root) const = 0;
    // Only the primary retains checkpoints for periodic reconciliation.
    // Queue selection still needs available() and dispatch-time admission.
    virtual bool primary_idle() const = 0;
    virtual bool available(const RefreshIntent& intent) = 0;
    // A slow state write or newly admitted query can consume spare capacity
    // after the preflight. False leaves the same turn queued without a worker.
    virtual bool begin_refresh(const LocalProjectRequest& request, const RefreshIntent& intent) = 0;
    virtual std::optional<Json> collect_refresh(const fs::path& root) = 0;
    virtual void cancel_refresh(const fs::path& root) noexcept = 0;
};

// The public synchronous watch adapter and service use the same controller.
Json run_local_watch_loop(const LocalProjectRequest& input, const std::vector<fs::path>& roots,
                          std::uint64_t samples, const std::function<bool()>& stopped,
                          const std::function<void()>& service_poll, const LocalEnrollmentHooks& enrollment,
                          const std::function<void(const fs::path&, const Json&)>& report,
                          const LocalRefresh& refresh, const LocalReaderDemand& reader_demand,
                          LocalCoordinator* coordinator,
                          const std::function<void(std::chrono::steady_clock::time_point)>& service_wait,
                          LocalRefreshDispatch* dispatch);
} // namespace shin::observer
