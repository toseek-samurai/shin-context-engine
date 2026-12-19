#include "local_refresh_pool.h"
#include "shin/observer/local_telemetry.h"
#include <uv.h>

namespace shin::observer {
RefreshCapacity RefreshCapacity::sample() {
    const auto total = uv_get_total_memory();
    const auto limit = uv_get_constrained_memory();
    const auto effective = limit ? std::min(total, limit) : total;
    // Some platforms report system availability even with an address-space
    // limit. Never treat that as more than the effective process budget.
    return {effective, std::min(effective, uv_get_available_memory()), uv_available_parallelism()};
}

void RefreshRun::sample(const LocalWorkerProcess& worker, Clock::time_point now) noexcept {
    if (stage.empty() || now < next_rss_sample) return;
    next_rss_sample = now + std::chrono::milliseconds(500);
    try {
        if (const auto rss = worker.rss_bytes()) {
            peak = std::max(peak, *rss);
            rss_peaks[stage] = std::max(*rss, rss_peaks.value(stage, std::uint64_t{0}));
        }
    } catch (...) { return; }
}

void RefreshRun::finish_stage(Clock::time_point now, std::optional<double> measured_ms) {
    if (stage.empty()) return;
    const auto duration = measured_ms.value_or(std::chrono::duration<double, std::milli>(now - last_progress).count());
    phases[stage] = phases.value(stage, 0.0) + duration;
}

bool RefreshRun::progress(const LocalWorkerProcess& worker, const Json& frame) {
    const auto name = frame.value("stage", "");
    const auto elapsed = frame.value("elapsed_ms", Json());
    if (!elapsed.is_number()) return false;
    const auto value = elapsed.get<double>();
    const auto now = Clock::now();
    if (!deadline.observe(name, value, now)) return false;
    finish_stage(now, std::max(0.0, value - elapsed_ms));
    if (stage != name) next_rss_sample = now;
    stage = name;
    elapsed_ms = value;
    last_progress = now;
    sample(worker, now);
    return true;
}

void RefreshRun::record(LocalTelemetry& telemetry, const char* outcome, const std::string& code,
                        const std::string& phase) {
    try {
        finish_stage(Clock::now(), {});
        const double sleep_ms = suspension.suspended_ms();
        // Civil-clock corrections cannot shorten the monotonic deadline.
        const double wall_ms = std::max({sleep_ms, std::chrono::duration<double, std::milli>(
            std::chrono::system_clock::now() - wall_started).count(),
            std::chrono::duration<double, std::milli>(Clock::now() - started).count()});
        if (!rss_peaks.empty()) work["worker_rss_peak_bytes"] = std::move(rss_peaks);
        telemetry.refresh_result(request.root, {{"outcome", outcome}, {"duration_ms", wall_ms},
            {"active_ms", suspension.available() ? Json(std::max(0.0, wall_ms - sleep_ms)) : Json(nullptr)},
            {"sleep_ms", suspension.available() ? Json(sleep_ms) : Json(nullptr)},
            {"error_code", code}, {"phase", phase}, {"last_stage", stage}, {"phases", phases}, {"work", work}});
    } catch (...) { return; } // Diagnostics cannot change authority or results.
}

bool LocalRefreshPool::available(bool interactive) {
    auto& first = slots_[0];
    auto& second = slots_[1];
    if (first.run && second.run) return false;
    const auto& busy = first.run ? first : second;
    if (!busy.run) return true;
    const auto now = Clock::now();
    // Brief idle checks normally finish before this timer. A waiting reader
    // bypasses the grace period but never the resource checks.
    const auto grace = busy.run->started + std::chrono::milliseconds(250);
    if (!interactive && now < grace) {
        reconsider_ = grace;
        return false;
    }
    if (now < next_memory_check_) return false;
    capacity_ = RefreshCapacity::sample();
    refusal_ = capacity_.refusal(busy.worker->rss_bytes(), busy.run->peak);
    if (!refusal_.empty()) {
        reconsider_ = next_memory_check_ = now + std::chrono::seconds(1);
        return false;
    }
    reconsider_ = Clock::time_point::max();
    return true;
}

LocalRefreshPool::Slot* LocalRefreshPool::find(const fs::path& root) noexcept {
    for (auto& slot : slots_)
        if (slot.run && slot.run->request.root == root) return &slot;
    return nullptr;
}

LocalRefreshPool::Slot& LocalRefreshPool::start(const LocalProjectRequest& request, const fs::path& executable) {
    for (const auto& slot : slots_) {
        if (!slot.run) continue;
        const auto& other = slot.run->request;
        if (other.root == request.root || other.maintenance_root_identity == request.maintenance_root_identity ||
            (!request.maintenance_workspace_identity.empty() &&
             other.maintenance_workspace_identity == request.maintenance_workspace_identity))
            throw Error("project-busy", "This project already has an active refresh.");
    }
    auto& slot = slots_[0].run ? slots_[1] : slots_[0];
    if (slot.run) throw Error("project-busy", "Both refresh workers are occupied.");
    auto run = std::make_unique<RefreshRun>(request);
    if (!slot.worker) {
        slot.worker = std::make_unique<LocalWorkerProcess>(executable, LocalWorkerRole::refresh);
        slot.generation = ++generation_;
    }
    slot.run = std::move(run);
    peak_concurrent_ = std::max<std::uint64_t>(peak_concurrent_, slots_[0].run && slots_[1].run ? 2 : 1);
    reconsider_ = Clock::time_point::max();
    return slot;
}

void LocalRefreshPool::release(Slot& slot, bool discard) noexcept {
    slot.run.reset();
    if (discard || slot.retire || &slot == &slots_[1]) slot.worker.reset();
    slot.retire = false;
    reconsider_ = Clock::time_point::max();
    next_memory_check_ = {};
    refusal_ = {};
}

void LocalRefreshPool::retire(const fs::path& root) noexcept {
    if (auto* active = find(root)) release(*active, true);
    // Only the primary can retain old native observation scopes. Let
    // another project's in-flight publication finish before dropping it.
    auto& primary = slots_[0];
    if (primary.run) primary.retire = true;
    else primary.worker.reset();
}

void LocalRefreshPool::wait_sources(std::vector<LocalReadySource>& sources, Clock::time_point& deadline) {
    if (reconsider_ > Clock::now()) deadline = std::min(deadline, reconsider_);
    for (auto& slot : slots_) {
        if (!slot.run) continue;
        sources.push_back(slot.worker->readiness());
        deadline = std::min(deadline, slot.run->deadline.next_deadline());
    }
}

std::optional<std::uint64_t> LocalRefreshPool::rss() const {
    std::uint64_t sum = 0;
    for (const auto& slot : slots_) {
        if (!slot.worker) continue;
        const auto bytes = slot.worker->rss_bytes();
        if (!bytes) return {};
        sum += *bytes;
    }
    return sum;
}

void LocalRefreshPool::status(Json& result) const {
    result["max_refresh_workers"] = slots_.size();
    result["refresh_workers"] = unsigned(bool(slots_[0].run)) + unsigned(bool(slots_[1].run));
    result["peak_refresh_workers"] = peak_concurrent_;
    result["refresh_pair_refusal"] = std::string(refusal_);
    result["refresh_pair_budget_bytes"] = capacity_.total ? Json(capacity_.budget()) : Json(nullptr);
}
} // namespace shin::observer
