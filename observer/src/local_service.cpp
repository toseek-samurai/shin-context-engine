#include "shin/observer/local_service.h"
#include "shin/observer/local_mcp_bridge.h"
#include "local_sessions.h"
#include "local_edit_index.h"
#include "shin/observer/local_publication.h"
#include "shin/observer/local_service_platform.h"
#include "shin/observer/local_rpc.h"
#include "shin/observer/local_worker_process.h"
#include "shin/observer/local_worker.h"
#include "shin/observer/local_supervision.h"
#include "shin/observer/local_registry.h"
#include "shin/observer/model_usage.h"
#include "shin/observer/local_telemetry.h"
#include "shin/observer/local_refresh_stages.h"
#include "shin/observer/resident_retention.h"
#include "local_startup.h"
#include "local_refresh_pool.h"
#include "local_wait_events.h"
#include "local_refresh_recovery.h"
#include "local_refresh_dispatch.h"
#include "source_discovery.h"
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <map>
#include <set>
#include <thread>
#include <utility>

namespace shin::observer {
namespace {
using Clock = std::chrono::steady_clock;
using local_rpc::reply;
using local_rpc::failure;
using local_rpc::project_response;
using local_rpc::validate_request;
using local_rpc::string_field;
constexpr std::size_t request_limit = 8192, response_limit = 128 * 1024, connection_limit = 8, worker_limit = 2;
constexpr std::size_t refusal_limit = 8;
constexpr std::size_t resident_limit = kLocalResidentProjectLimit;
constexpr std::size_t waiting_limit = 4;
constexpr auto admission_wait_limit = std::chrono::seconds(5);
constexpr auto execution_wait_limit = kExecutionWaitLimit;
constexpr const char* refresh_retry_advice =
    " Continue useful work with direct sources. If Shin would help at a later task checkpoint, "
    "try one fresh query for the same project and use its new snapshot for inspect/read. "
    "Avoid polling or disabling Shin for the rest of the chat after one temporary failure.";
void require_not_cancelled(const ServiceCancelled& cancelled) {
    if (cancelled && cancelled()) throw Error("service-request-cancelled", "Local request was cancelled.");
}
bool resident_ready(const Json& status, const fs::path& root) {
    const auto& entries = status.at("resident_projects");
    return std::any_of(entries.begin(), entries.end(), [&](const Json& entry) {
        return entry.at("root") == root.string() && entry.at("ready") == true;
    });
}


enum class AdmissionWait { preparation, project, capacity };

class Connection {
public:
    explicit Connection(std::unique_ptr<ServiceChannel> input) : socket(std::move(input)) {}
    std::unique_ptr<ServiceChannel> socket;
    std::string method = "unknown", input, output, request_id, session_id, parent_request_id, model_id, snapshot;
    std::uint64_t admission_retries = 0, admission_order = 0;
    AdmissionWait wait_reason = AdmissionWait::preparation;
    AdmissionIntervals intervals;
    double wait_ms = 0;
    std::chrono::milliseconds readiness_wait{admission_wait_limit};
    Clock::duration contention_left = execution_wait_limit;
    bool executed = false;
    fs::path root;
    bool metric_recorded = false, done = false, stop_reply = false, reply_sent = false;
    bool capacity_refusal = false;
    bool resident_pending = false, admission_pending = false, waited_for_resident = false, diagnostic = false;
    bool selection_candidate = false, selection_attempted = false, request_counted = false;
    ReaderRetry reader_retry = ReaderRetry::none;
    bool deferred_edit = false;
    unsigned selection_interruptions = 0;
    bool session_operation() const { return method == "checkpoint" || method == "resume"; }
    bool can_select(const std::string& head) const {
        return selection_candidate && !selection_attempted && (method == "query" || snapshot == head || LocalEditIndex::token(snapshot));
    }
    bool selecting() const { return resident_pending && selection_attempted && !executed; }
    void account_selection_wait() {
        if (selecting()) wait_ms = std::chrono::duration<double, std::milli>(Clock::now() - received).count();
    }
    Clock::time_point readiness_deadline() const { return received + readiness_wait; }

    // Only time queued for an occupied reader or execution slot spends the
    // short budget. Neither a wakeup nor a change of queue replenishes it.
    void leave_contention(Clock::time_point now) {
        if (admission_pending && wait_reason != AdmissionWait::preparation)
            contention_left = std::max(Clock::duration::zero(), deadline - now);
    }
    void wait_for(AdmissionWait reason, Clock::time_point now,
                  AdmissionIntervals::Cause preparing = AdmissionIntervals::qualification) {
        intervals.enter(reason == AdmissionWait::preparation ? preparing :
            reason == AdmissionWait::project ? AdmissionIntervals::project : AdmissionIntervals::capacity, now);
        if (reason == AdmissionWait::preparation) {
            leave_contention(now);
            deadline = readiness_deadline();
        } else if (!admission_pending || wait_reason == AdmissionWait::preparation) {
            const auto start = admission_pending ? now : received;
            deadline = std::min(readiness_deadline(), start + contention_left);
        }
        wait_reason = reason;
        admission_pending = true;
    }
    // A selection which supplied no evidence keeps its FIFO position and
    // original admission deadline. Never replay a delivered request.
    void await_generation() {
        resident_pending = false;
        wait_for(AdmissionWait::preparation, Clock::now(), AdmissionIntervals::publication);
        waited_for_resident = true;
        next_admission = {};
    }
    std::unique_ptr<LocalWorkerProcess> session_worker;
    std::string session_snapshot;
    Clock::time_point worker_started{};
    Clock::time_point deadline = Clock::now() + std::chrono::seconds(2), received{}, next_admission{};
};
enum class ReaderDemand { background, probe, interactive };
struct Resident {
    explicit Resident(const fs::path& executable) : process(executable, LocalWorkerRole::resident) {}
    LocalWorkerProcess process;
    // A native event only withdraws readiness. Partial retrieval requires
    // a complete stale observation of this same published head.
    enum class Scope { current, changed, selecting, replaced };
    enum class Preload { none, reading, waiting, warming_cache, confirmed };
    Preload preload = Preload::none;
    std::string confirmation;
    SelectionDemand selection_demand;
    bool retiring_selection = false;
    bool cache_requested = false;
    bool opening_helper = false;
    bool unconfirmed() const { return preload != Preload::none && preload != Preload::confirmed; }
    Scope scope = Scope::current;
    bool ready = false;
    bool current() const { return ready && scope == Scope::current; }
    std::optional<std::uint64_t> startup_revision;
    std::string request_id, peer_id, snapshot;
    // Only until the end of this coordinator turn. Never delay a single
    // read to form a pair or add a request to an already running command.
    std::optional<Json> outgoing;
    bool owns(const std::string& id) const {
        return !id.empty() && (id == request_id || id == peer_id);
    }
    bool edit_checkpoint = false;
    Clock::time_point drain_until = Clock::time_point::max();
    void finish_request() {
        request_id = std::exchange(peer_id, {});
        edit_checkpoint = false;
        if (request_id.empty()) drain_until = Clock::time_point::max();
    }
    Clock::time_point selection_not_before{};
    std::string selection_inventory, selection_edits;
    std::uint64_t selection_cutoff = 0;
    Json preparation;
    Clock::time_point deadline = Clock::now() + std::chrono::seconds(60);
    ResidentActivity activity;
};

struct QualifiedProject {
    std::string root_identity, workspace_identity, snapshot;
    Json source_coverage = nullptr;
    std::string live_qualification;
    std::uint64_t refresh_epoch = 0;
    bool first_reconciliation = false;
    bool checkpoint_requested = false;
};

class Service final : public LocalRefreshDispatch {
public:
    Service(const LocalProjectRequest& input, const std::vector<fs::path>& roots, const fs::path& binary, bool registered, bool managed,
            LocalCoordinator& coordinator)
        : home(fs::absolute(input.home).lexically_normal()), directory(local_service_directory(home)), executable(fs::canonical(binary)),
          registry_mode(registered), supervised(managed), events(coordinator) {
        executable_id = service_executable_identity(executable);
        mcp_runtime = local_mcp_runtime_binding(executable);
        ensure_private_directory(directory);
        owner = std::make_unique<StateStore>(directory, true);
        for (const auto& root : roots) {
            const auto canonical = fs::canonical(root);
            bindings.emplace(canonical.string(), std::pair{directory_identity(canonical),
                directory_identity(home / "projects" / digest(canonical.string()), true)});
        }
        endpoint = make_service_endpoint(home);
        telemetry.open_history(directory / "history", home / "mcp-history");
    }

    ~Service() {
        connections.clear();
        residents.clear();
        telemetry.close_history();
    }

    void poll() {
        events.poll_signals();
        poll_residents();
        trim_resident_memory();
        telemetry.sample(active_workers(), [this] {
            std::optional<std::uint64_t> rss = std::uint64_t{0};
            const auto account = [&](const std::optional<std::uint64_t>& bytes) {
                if (rss && bytes) *rss += *bytes;
                else rss.reset();
            };
            for (const auto& [root, reader] : residents) { (void)root; account(reader->process.rss_bytes()); }
            for (const auto& client : connections) if (client->session_worker) account(client->session_worker->rss_bytes());
            account(refreshes.rss());
            return rss;
        });
        endpoint->verify();
        for (std::size_t count = 0; count < connection_limit; ++count) {
            // Separate bounded framing slots deliver correlated refusals. Once
            // these fill, leave peers in the bounded native backlog, not a
            // silently accepted-and-closed connection.
            if (connections.size() >= connection_limit + refusal_limit) break;
            auto channel = endpoint->accept();
            if (!channel) break;
            const auto admitted = std::count_if(connections.begin(), connections.end(),
                [](const auto& client) { return !client->done && !client->capacity_refusal; });
            auto client = std::make_unique<Connection>(std::move(channel));
            client->capacity_refusal = static_cast<std::size_t>(admitted) >= connection_limit;
            connections.push_back(std::move(client));
        }
        for (auto& client : connections) process(*client);
        for (auto it = residents.begin(); it != residents.end();) {
            const auto current = it++;
            auto& reader = *current->second;
            if (!reader.outgoing) continue;
            try {
                reader.process.send(*reader.outgoing, Clock::now() + std::chrono::seconds(1));
                if (!reader.peer_id.empty()) ++shared_read_pairs;
                reader.outgoing.reset();
            } catch (...) {
                const auto root = current->first;
                discard_resident(root, "resident-disconnected");
            }
        }
        std::erase_if(connections, [](const auto& client) { return client->done; });
        if (!stopping) start_readers();
    }

    void wait(Clock::time_point deadline) {
        if (stopping || events.stopped()) return;
        deadline = std::min(deadline, next_memory_check);
        std::vector<LocalReadySource> sources;
        if (connections.size() < connection_limit + refusal_limit) sources.push_back(endpoint->readiness());
        for (auto& client : connections) {
            if (client->done) continue;
            deadline = std::min(deadline, client->deadline);
            if (client->admission_pending) deadline = std::min(deadline, client->next_admission);
            try { sources.push_back(client->socket->readiness(!client->output.empty())); }
            catch (const Error&) { sources.push_back({-1, false, true}); }
            if (client->session_worker) sources.push_back(client->session_worker->readiness());
        }
        for (auto& [root, reader] : residents) {
            (void)root;
            sources.push_back(reader->process.readiness());
            if (!reader->ready) deadline = std::min(deadline, reader->deadline);
            deadline = std::min(deadline, reader->drain_until);
        }
        refreshes.wait_sources(sources, deadline);
        events.wait(deadline, sources);
    }

    bool stopping = false;
    std::uint64_t undelivered_stop_replies = 0;
    void drain_stop_replies() {
        // A large telemetry reply may require several writes. Do not destroy the
        // socket with the shutdown acknowledgement still only partially sent.
        const auto deadline = Clock::now() + std::chrono::seconds(2);
        for (auto& client : connections) {
            if (!client->stop_reply || client->done) continue;
            try {
                if (!client->output.empty()) service_write(*client->socket, client->output, deadline);
                client->socket->finish_reply(deadline, {});
            }
            catch (const Error&) { ++undelivered_stop_replies; }
            client->output.clear();
            client->done = true;
        }
    }
    LocalTelemetry telemetry;
    bool reader_warming(const fs::path& root) const override {
        const auto reader = residents.find(root.string());
        if (reader == residents.end() || reader->second->ready || reader->second->startup_revision) return false;
        const auto current = qualified.find(reader->first);
        return current != qualified.end() && current->second.first_reconciliation &&
               current->second.snapshot == reader->second->snapshot;
    }
    bool selection_waiting(const fs::path& root) const override {
        const auto found = residents.find(root.string());
        if (found == residents.end()) return false;
        const auto& reader = *found->second;
        if (!reader.ready || reader.scope != Resident::Scope::changed || reader.retiring_selection ||
            reader.startup_revision || !reader.preparation.value("refresh_selection", false)) return false;
        const auto now = Clock::now();
        return std::any_of(connections.begin(), connections.end(), [&](const auto& client) {
            return client->admission_pending && client->wait_reason == AdmissionWait::preparation &&
                !client->done && !client->reply_sent && client->output.empty() && now < client->deadline &&
                client->root == root && client->can_select(reader.snapshot);
        });
    }
    bool primary_idle() const override { return refreshes.primary_idle(); }
    bool available(const RefreshIntent& intent) override {
        return refreshes.available(intent, active_workers() >= worker_limit);
    }

    // Explicit roots keep their all-or-error startup barrier. Once watched
    // they use the same independent refreshes as registered projects.
    Json admit_explicit(const LocalProjectRequest& request, const std::function<bool()>& stopped) {
        if (!begin_refresh(request, {}))
            throw Error("project-busy", "Explicit project admission is already occupied.");
        for (;;) {
            poll();
            if (stopping || stopped()) {
                cancel_refresh(request.root);
                throw Error("refresh-stopped", "Service stopped during project admission.");
            }
            if (auto result = collect_refresh(request.root)) return std::move(*result);
            wait(Clock::now() + std::chrono::seconds(1));
        }
    }

    bool begin_refresh(const LocalProjectRequest& input, const RefreshIntent& intent) override {
        auto request = input;
        // An explicit watch's first admission has not returned its workspace
        // identity yet. Use only the service's already verified binding, so an
        // early waiting query cannot start an unbound resident from that result.
        if (const auto binding = bindings.find(request.root.string()); binding != bindings.end()) {
            if (binding->second.first != request.maintenance_root_identity ||
                (!request.maintenance_workspace_identity.empty() &&
                 binding->second.second != request.maintenance_workspace_identity))
                throw Error("registry-binding-changed", "The watch no longer matches the service binding.");
            request.maintenance_workspace_identity = binding->second.second;
        }
        if (service_executable_identity(executable) != executable_id)
            throw Error("service-executable-changed", "Restart after replacing the native executable.");
        auto* reserved = refreshes.try_start(request, executable, intent, active_workers() >= worker_limit);
        if (!reserved) return false;
        auto& slot = *reserved;
        try {
            Json payload{{"schema_version", "shin.local-refresh.v1"}, {"version", SHIN_OBSERVER_VERSION},
                {"core_version", SHIN_VERSION}, {"root", request.root.string()}, {"home", request.home.string()},
                {"root_identity", request.maintenance_root_identity},
                {"workspace_identity", request.maintenance_workspace_identity},
                {"worktree", request.maintenance_worktree}, {"diagnostics", true}};
            const auto root = request.root.string();
            // A resident reader can already be answering the first requests
            // during initial reconciliation. Share the existing IO ceiling
            // without deferring the inventory or suppressing any byte check.
            if (slot.run->constrained ||
                (!intent.interactive && intent.cause == RefreshCause::initial && qualified.contains(root))) {
                payload["constrained"] = true;
                slot.run->work["parallelism_limit"] = RefreshPressure::constrained_workers;
            }
            // A replaced worker and the first reconciliation after admission have
            // no idle checkpoint. Compare the last doctor's result only after
            // an independent byte inventory and verified snapshot load.
            // A failed isolated attempt can leave an older idle checkpoint
            // on the primary. Only the failing project owes a fresh audit.
            if (intent.cause == RefreshCause::retry || project_blockers.contains(root))
                payload["requalify"] = true;
#ifdef __APPLE__
            else if (intent.cause == RefreshCause::change)
                payload["change_pending"] = true;
#endif
            if (const auto prior = qualified.find(root); prior != qualified.end() &&
                (prior->second.refresh_epoch != slot.generation || prior->second.first_reconciliation) &&
                !prior->second.live_qualification.empty())
                payload["live_qualification"] = prior->second.live_qualification;
            slot.worker->send(payload, Clock::now() + std::chrono::seconds(2),
                              [&] { return stopping || events.stopped(); });
            return true;
        } catch (const Error& error) {
            refresh_failure(slot, error, true);
            throw;
        } catch (...) {
            refreshes.release(slot, true);
            throw;
        }
    }

    void cancel_preload(const fs::path& root) noexcept {
        for (auto it = residents.begin(); it != residents.end(); ++it) {
            if (it->second->unconfirmed() && root == it->first) {
                // No request has been dispatched to this reader. Closing its
                // pipe also releases the observation lock on the new head.
                residents.erase(it);
                return;
            }
        }
    }

    void cancel_refresh(const fs::path& root) noexcept override {
        cancel_preload(root);
        if (auto* slot = refreshes.find(root)) refreshes.release(*slot, true);
    }

    void refresh_failure(LocalRefreshPool::Slot& slot, const Error& error, bool incomplete) {
        cancel_preload(slot.run->request.root);
        const bool lost = incomplete && error.code == "service-disconnected";
        const bool paused = error.code == "refresh-suspended";
        const auto code = lost ? "refresh-worker-disconnected" : error.code;
        slot.run->record(telemetry, paused ? "paused" : "error", code, paused ? "coalescing" : "unknown");
        refreshes.release(slot, incomplete || error.code == "refresh-worker-failed");
        if (lost) throw Error(code, refresh_recovery(code)->message);
    }

    std::optional<Json> collect_refresh(const fs::path& path) override {
        auto* active = refreshes.find(path);
        if (!active) throw Error("refresh-worker-failed", "Missing project refresh.");
        auto& slot = *active;
        auto& run = *slot.run;
        const auto& request = run.request;
        bool completed_reply = false;
        try {
            const auto root = path.string();
            run.sample(*slot.worker, Clock::now());
            const auto progress = [&](const Json& frame) {
                if (!run.progress(*slot.worker, frame) || run.stage != "source-cache-transfer") return;
                const auto found = residents.find(root);
                if (found != residents.end()) {
                    auto& reader = *found->second;
                    if (reader.scope != Resident::Scope::selecting) return;
                    reader.scope = Resident::Scope::replaced;
                    if (!reader.request_id.empty()) {
                        reader.retiring_selection = true;
                        return;
                    }
                }
                try_preload(run, root);
            };
            auto reply = slot.worker->poll_reply(run.deadline.operation_deadline(), [&] {
                return stopping || events.stopped() || run.deadline.expired();
            }, progress);
            if (!reply) {
                // Process the worker frames first. A completed publication
                // must win over a timer that became due in the same turn.
                if (run.deferred_preload && Clock::now() >= run.deferred_preload->due)
                    try_preload(run, root);
                return {};
            }
            auto& result = *reply;
            if (!result.is_object() || !result.contains("ok") || !result.at("ok").is_boolean())
                throw Error("refresh-worker-failed", "Invalid refresh worker response.");
            run.work.update(result.value("refresh_work", Json::object()));
            auto verified = result.value("live_qualification", std::string{});
            result.erase("live_qualification");
            auto inventory = result.value("selection_inventory", std::string{});
            auto edits = result.value("selection_edits", std::string{});
            result.erase("selection_inventory");
            result.erase("selection_edits");
            if (result.contains("error")) {
                const auto& refusal = result.at("error");
                Error error(refusal.at("code"), refusal.at("message"), refusal.value("diagnostic", Json()));
                completed_reply = result.at("ok") == false;
                throw error;
            }
            // Preparation is never performed in a caller's query path. The child
            // qualifies changed generations; idle replies retain an in-memory proof
            // only behind native-event, metadata and current-authority fences.
            if (result.at("ok") == true && (result.value("phase", "") == "current" || result.value("phase", "") == "partial")) {
                const auto snapshot = result.value("snapshot_id", result.value("observation", Json::object()).value("snapshot_id", ""));
                const auto existing = residents.find(request.root.string());
                const bool partial = result.value("phase", "") == "partial";
                if (existing != residents.end() && existing->second->ready &&
                    (existing->second->preparation.value("retained_profile", false) != partial ||
                     (partial && (existing->second->preparation.value("profile_revision", Json()) != result.value("profile_revision", Json()) ||
                                  existing->second->preparation.value("source_coverage", Json()) != result.value("source_coverage", Json())))))
                    discard_resident(request.root.string(), "project-updating");
                if (const auto prior = qualified.find(root); prior != qualified.end() &&
                    run.work.value("idle_checkpoint_hit", false) && prior->second.snapshot == snapshot &&
                    prior->second.refresh_epoch == slot.generation)
                    verified = prior->second.live_qualification;
                const bool first_reconciliation = result.value("rebuilt", false) || !qualified.contains(root);
                qualified[root] = {request.maintenance_root_identity, request.maintenance_workspace_identity, snapshot,
                    result.value("source_coverage", Json()), std::move(verified), slot.generation, first_reconciliation};
                resident_errors.erase(request.root.string());
                const auto demand = reader_requests.find(request.root.string());
                const bool waiting = demand != reader_requests.end() && demand->second > Clock::now();
                prepare_resident(request, snapshot, waiting ? ReaderDemand::interactive : ReaderDemand::background);
            } else {
                qualified.erase(root);
                const auto found = residents.find(root);
                const auto observation = result.value("observation", Json::object());
                if (found != residents.end() && found->second->ready &&
                    found->second->preparation.value("refresh_selection", false) &&
                    result.at("ok") == true && result.value("phase", "") == "coalescing" &&
                    result.value("refresh_authority", "") == "private-bootstrap" &&
                    !result.value("recovery_pending", false) && !result.contains("error") &&
                    observation.is_object() && observation.value("status", "") == "stale" &&
                    observation.value("snapshot_id", Json()) == found->second->snapshot && !project_blockers.contains(root)) {
                    if (found->second->scope != Resident::Scope::selecting)
                        found->second->selection_cutoff = admission_sequence;
                    found->second->scope = Resident::Scope::selecting;
                    found->second->selection_inventory = std::move(inventory);
                    found->second->selection_edits = std::move(edits);
                    wake_admissions();
                } else discard_resident(root, "project-updating");
            }
            const auto code = result.contains("error") ? result.at("error").value("code", "refresh-failed") :
                (result.value("ok", false) ? std::string{} : std::string("refresh-failed"));
            run.record(telemetry, code.empty() ? "success" : "error", code, result.value("phase", "unknown"));
            refreshes.release(slot, false);
            return reply;
        } catch (const Error& error) {
            if (!completed_reply && (error.code == "service-timeout" ||
                (error.code == "service-request-cancelled" && run.deadline.expired()))) {
                Error timeout("refresh-timeout", "Refresh stalled for 60 seconds in one stage or exceeded its 3-minute operation deadline.");
                refresh_failure(slot, timeout, true);
                throw timeout;
            }
            refresh_failure(slot, error, !completed_reply);
            throw;
        } catch (...) {
            cancel_preload(path);
            run.record(telemetry, "error", "refresh-worker-failed", "unknown");
            refreshes.release(slot, true);
            throw;
        }
    }
    void enrollment_result(const LocalProjectRequest& request, const std::string& error, unsigned retry_after_ms) {
        if (request.root.empty()) { registry_error = error; return; }
        const auto root = request.root.string();
        if (!error.empty()) {
            qualified.erase(root); discard_resident(root, error); enrollment_errors[root] = error;
            const bool pending = error == "writer-busy" || error == "project-busy";
            const Json detail = pending ? Json{{"ok", false}, {"phase", "coalescing"}, {"retry_reason", error}} :
                Json{{"ok", false}, {"error", {{"code", error}, {"message", "Registered project preparation requires attention."}}}};
            project_state(request.root, {{"phase", pending ? "coalescing" : "blocked"},
                {"ticks", 0}, {"publications", 0}, {"failures", pending ? 0 : 1}, {"retry_after_ms", retry_after_ms},
                {"refresh_authority", "unqualified"},
                {"last_result", detail}});
            return;
        }
        bindings.emplace(root, std::pair{request.maintenance_root_identity, request.maintenance_workspace_identity});
        enrollment_errors.erase(root);
    }
    void retire_project(const fs::path& root) {
        std::erase_if(startup_queue, [&](const auto& item) { return item.root == root.string(); });
        initial_qualifications.erase(root.string());
        // Release native watches for detached scopes as well as their readers.
        refreshes.retire(root);
        discard_resident(root.string(), "project-detached");
        bindings.erase(root.string());
        enrollment_errors.erase(root.string());
        resident_errors.erase(root.string());
        project_blockers.erase(root.string());
        qualified.erase(root.string());
        reader_requests.erase(root.string());
        qualification_requests.erase(root.string());
        telemetry.detach(root);
    }
    void project_state(const fs::path& root, const Json& state) {
        const auto phase = state.value("phase", "");
        if (phase == "current" || phase == "partial") initial_qualifications.erase(root.string());
        const auto last = state.value("last_result", Json());
        const auto retry = last.is_object() ? last.value("retry_reason", "") : std::string{};
        const bool source_race = phase == "coalescing" &&
            (retry == "refresh-superseded" || retry == "file-changed-during-verification");
        if (phase == "current" || phase == "partial" || source_race)
            project_blockers.erase(root.string());
        if (phase == "blocked") {
            const auto result = state.value("last_result", Json::object());
            const auto error = result.value("error", Json::object());
            const auto code = validation_identifier(error.value("code", Json()));
            const auto diagnostic = error.value("diagnostic", Json());
            const auto reason = validation_failure_reason(diagnostic);
            std::string message;
            if (const auto* advice = refresh_recovery(code)) {
                message = advice->message;
            } else if (code == "source-cache-busy") {
                message = "Another operation is using the private search cache. Shin will retry verification automatically.";
            } else if (verification_timeout(code)) {
                message = std::string("This refresh exceeded its worker deadline. The service will retry qualification automatically.") + refresh_retry_advice;
            } else if (code == "route-revision-conflict") {
                message = "Project settings changed and require owner review. Previous index preserved. "
                    "For profile changes, use View changes in Shin Monitor or read-only shin-ce profile-review "
                    "with this project's verified root and home. Marker or route configuration changes require "
                    "separate operator review. Repeating queries or reconnecting MCP does not approve changes. "
                    "Report this blocker and continue useful work with direct sources. After explicit acceptance, "
                    "wait for background qualification and verify readiness with a fresh query.";
            } else if (code == "access-denied") {
                message = "Shin cannot read part of this project because access was denied. Ask the operator to review "
                    "file access; Shin will check again automatically. Previous index preserved. Do not change permissions automatically.";
            } else if (code == "resource-exhausted") {
                message = "Shin could not obtain the system resources needed to read this project. Ask the operator "
                    "to review available memory and file handles. Previous index preserved; project settings need no automatic change.";
            } else if (code == "source-io-error") {
                message = "Shin could not read project data. Ask the operator to check storage availability and the "
                    "reported diagnostic. Previous index preserved; rebuilding the index is not a repair for a read failure.";
            } else if (reason == "missing-required-path") {
                message = "Current project context is unavailable: a required document was not found in search results. "
                    "This does not show that the document is missing from disk.";
                for (const auto& path : validation_failure_expected_paths(diagnostic))
                    message += " Expected document: " + path + ".";
                message += " After project changes, Shin will check again. If the file is present and the failure persists, "
                    "save this diagnostic for Shin support; validation settings do not need changes. Previous index preserved.";
            } else {
                message = "Current project context is unavailable: refresh check failed" +
                    (reason.empty() ? std::string{} : " (" + reason + ")") +
                    ". Previous index preserved. Report this blocker to the user; direct-source fallback is not restored Shin readiness.";
            }
            project_blockers[root.string()] = error_json(Error(code.empty() ? "project-check-failed" : code,
                message, error.value("diagnostic", Json())));
        }
        // Sleep/retry is not successful qualification. Keep an earlier blocker
        // visible while retrying, just as it remains enforced on the read path.
        auto visible = state;
        if (const auto blocker = project_blockers.find(root.string());
            blocker != project_blockers.end() && phase != "blocked") {
            visible["phase"] = "blocked";
            visible["last_result"] = {{"ok", false}, {"error", blocker->second}};
        }
        telemetry.record(root, visible);
        if (phase != "checking" && phase != "current" && phase != "partial") {
            qualified.erase(root.string());
            const auto found = residents.find(root.string());
            // A superseded refresh has no valid selection proof. Only a new
            // successful stale observation of this same head can enable
            // selected reads again.
            if (source_race && last.value("phase", "") == "coalescing" && !last.value("ok", true) &&
                state.value("refresh_authority", "") == "private-bootstrap" &&
                found != residents.end() && found->second->ready &&
                !found->second->startup_revision && found->second->preparation.value("refresh_selection", false) &&
                !enrollment_errors.contains(root.string()) && park_for_observation(root.string(), *found->second)) {
                found->second->scope = Resident::Scope::changed;
                wake_admissions();
                return;
            }
            if (phase != "coalescing" || found == residents.end() ||
                found->second->scope != Resident::Scope::selecting || !last.is_object() || !last.value("ok", false) ||
                last.value("phase", "") != "coalescing" || project_blockers.contains(root.string()))
                discard_resident(root.string(), "project-updating");
        }
    }
    void retire_detached_errors() {
        std::vector<std::string> retired;
        for (const auto& [root, error] : enrollment_errors) {
            (void)error;
            try {
                if (local_project_lifecycle(home / "projects" / digest(root)).phase != "active") retired.push_back(root);
            } catch (const std::exception&) {
                // An unreadable lifecycle retains its diagnostic and active isolation.
                continue;
            }
        }
        for (const auto& root : retired) retire_project(root);
    }
    std::set<fs::path> preparing_projects;
    void queue_startup(const LocalProjectRequest& request, const std::string& snapshot, std::uint64_t revision) {
        if (registry_mode) initial_qualifications.insert(request.root.string());
        else project_state(request.root, {{"phase", "starting"}, {"ticks", 0}, {"publications", 0}, {"failures", 0},
                                          {"refresh_authority", "unqualified"}});
        startup_queue.push_back({request.root.string(), snapshot, revision});
    }
    bool reader_starting(const fs::path& path) const {
        const auto root = path.string();
        const auto reader = residents.find(root);
        return (reader != residents.end() && reader->second->startup_revision) ||
            std::any_of(startup_queue.begin(), startup_queue.end(), [&](const auto& item) { return item.root == root; });
    }
    std::vector<fs::path> reader_demand() {
        const auto expired = [&](const auto& entry) {
            return entry.second <= Clock::now() || qualified.contains(entry.first) ||
                   (!bindings.contains(entry.first) && !preparing_projects.contains(entry.first));
        };
        std::erase_if(reader_requests, expired);
        std::erase_if(qualification_requests, expired);
        std::set<fs::path> roots;
        for (const auto& [root, until] : reader_requests) { (void)until; roots.emplace(root); }
        // Notes can wake qualification without demanding a source reader or
        // evicting another project's reader when qualification completes.
        for (const auto& [root, until] : qualification_requests) { (void)until; roots.emplace(root); }
        // A short-lived worker leaves no idle checkpoint. After a real read,
        // reconcile that scope on the primary when it becomes free, without
        // delaying the response or forcing a scan of every idle sibling.
        if (refreshes.primary_idle()) {
            for (const auto& [root, project] : qualified)
                if (project.checkpoint_requested) roots.emplace(root);
        }
        return {roots.begin(), roots.end()};
    }
private:
    void record_result(Connection& client, Json metric) {
        if (client.metric_recorded) return;
        metric["service_duration_ms"] = client.received == Clock::time_point{} ? Json(nullptr) :
            Json(std::chrono::duration<double, std::milli>(Clock::now() - client.received).count());
        metric["reader_state"] = client.waited_for_resident ? "cold" : "warm";
        metric["purpose"] = client.diagnostic ? "diagnostic" : "unclassified";
        metric["stage"] = client.executed ? "execution" : "admission";
        metric["request_id"] = client.request_id.empty() ? "" : digest(client.request_id);
        metric["session_id"] = client.session_id;
        metric["model_id"] = client.model_id;
        metric["parent_request_id"] = client.parent_request_id;
        metric["generation_id"] = client.snapshot.empty() ? "" : digest(client.snapshot);
        metric["wait_ms"] = client.wait_ms;
        auto intervals = client.intervals.finish(Clock::now());
        if (const auto it = metric.find("reader_wait_ms"); it != metric.end() && it->is_object()) {
            for (auto key : AdmissionIntervals::reader_names)
                if (it->contains(key)) intervals[key] = it->at(key);
        }
        if (!intervals.empty()) metric["wait_events_ms"] = std::move(intervals);
        metric["admission_retries"] = client.admission_retries;
        telemetry.request_result(client.root, client.method, metric);
        client.metric_recorded = true;
    }

    void wake_admissions() {
        for (auto& client : connections) if (client->admission_pending) client->next_admission = Clock::time_point{};
    }

    void session_needs_refresh(const Connection& client) {
        const auto root = client.root.string();
        const auto current = qualified.find(root);
        // A delayed session result cannot invalidate a newer publication.
        if (current != qualified.end() && current->second.snapshot != client.session_snapshot) return;
        qualified.erase(root);
        qualification_requests.try_emplace(root, client.received + kReaderDemandLifetime);
        // Stop new full reads. The independent reader still owns any request
        // in flight and checks its own authority, snapshot and source bytes.
        // Only the refresh worker can authorize a selection on a stale head.
        const auto reader = residents.find(root);
        if (reader != residents.end() && reader->second->snapshot == client.session_snapshot &&
            reader->second->scope == Resident::Scope::current)
            reader->second->scope = Resident::Scope::changed;
    }

    bool park_for_observation(const std::string& root, Resident& reader) {
        if (reader.scope == Resident::Scope::replaced || reader.retiring_selection) return false;
        if (reader.request_id.empty()) return true;
        // Permit only dispatched, undelivered full reads. A selection,
        // cancellation or exhausted retry still retires the reader.
        const auto now = Clock::now();
        auto until = now + execution_wait_limit;
        std::size_t pending = 0;
        for (const auto& client : connections) {
            if (!client->resident_pending || client->root.string() != root) continue;
            if (!reader.owns(client->request_id) || !client->can_select(reader.snapshot) ||
                !client->executed || client->reader_retry != ReaderRetry::none ||
                client->done || client->reply_sent || !client->output.empty()) return false;
            until = std::min(until, client->readiness_deadline());
            ++pending;
        }
        if (until <= now || pending != (reader.peer_id.empty() ? 1u : 2u) ||
            waiting_requests() + pending > waiting_limit) return false;
        // Detach clients before reading any replies. Keep the resident IDs
        // and execution slots occupied until the old frames drain. No bytes
        // from these frames can reach clients requeued for fresh admission.
        withdraw_requests(root, "project-updating", nullptr);
        reader.drain_until = std::min(reader.drain_until, until);
        return true;
    }

    void withdraw_requests(const std::string& root, const std::string& code, const Json& diagnostic) {
        for (auto& client : connections) {
            if ((!client->resident_pending && !client->admission_pending && !client->session_worker) || client->root.string() != root) continue;
            // Session work owns an independent, fully fenced snapshot. A source
            // reader being replaced does not cancel it. Authority/lifecycle
            // retirement still stops the owned worker, with no automatic replay.
            const bool reader_loss = code == "project-updating" || code == "resident-disconnected" ||
                retryable_preparation(code) ||
                code == "client-disconnected" || code == "service-timeout";
            if (client->session_operation() && reader_loss) continue;
            client->account_selection_wait();
            if (client->selecting() && code == "project-updating") client->await_generation();
            // Publication can retire an automatic reader before its first
            // reply reaches the service. This is the same one-shot retry as
            // a rejected closing fence. The original FIFO ticket, snapshot,
            // waiting capacity and deadline still apply. Never replay a
            // session operation, a selection or a reply already in delivery.
            if (code == "project-updating" && client->resident_pending && client->executed &&
                !client->selection_attempted && client->reader_retry == ReaderRetry::none &&
                (client->method == "query" || client->method == "read") &&
                !client->done && !client->reply_sent && client->output.empty() &&
                !project_blockers.contains(root) && !enrollment_errors.contains(root) &&
                Clock::now() < client->readiness_deadline() && waiting_requests() < waiting_limit) {
                const auto current = residents.find(root);
                if (current != residents.end() && current->second->ready &&
                    current->second->owns(client->request_id) &&
                    current->second->preparation.value("refresh_selection", false)) {
                    client->reader_retry = ReaderRetry::automatic;
                    client->await_generation();
                    continue;
                }
            }
            // An admitted wait has not executed. A peer's cancellation or a
            // transient reader loss must not cancel it or reset its deadline.
            // Every authority/freshness check runs again before its first dispatch.
            if (client->admission_pending && reader_loss) {
                const auto now = Clock::now();
                if (now < client->deadline) client->wait_for(AdmissionWait::preparation, now);
                continue;
            }
            client->resident_pending = false;
            client->admission_pending = false;
            client->session_worker.reset();
            client->output = failure(client->request_id, code, "Project reader is unavailable.", diagnostic).dump() + '\n';
            record_result(*client, {{"error_code", code}});
        }
    }

    void discard_resident(const std::string& root, const std::string& code, const Json& diagnostic = nullptr) {
        withdraw_requests(root, code, diagnostic);
        residents.erase(root);
        wake_admissions();
    }

    struct Startup {
        std::string root, snapshot;
        std::uint64_t revision;
    };
    std::vector<Startup> startup_queue;
    // Registration may precede the first full check. A failed fallback is
    // still an enrollment error until this activation first qualifies.
    std::set<std::string> initial_qualifications;

    void start_readers() {
        // Use only free resident slots. An ordinary serial tick will qualify
        // standby roots and any failed attempt. Reads keep their original FIFO
        // deadline and never execute until a complete ready frame arrives.
        while (!startup_queue.empty()) {
            if (resident_memory_limited || residents.size() >= resident_limit) {
                startup_queue.clear();
                break;
            }
            const auto active = std::count_if(residents.begin(), residents.end(),
                [](const auto& entry) { return !entry.second->ready; });
            if (static_cast<std::size_t>(active) >= worker_limit) break;
            auto next = std::find_if(startup_queue.begin(), startup_queue.end(),
                [&](const auto& item) { return reader_requests.contains(item.root); });
            if (next == startup_queue.end()) next = startup_queue.begin();
            const auto item = std::move(*next);
            startup_queue.erase(next);
            const auto binding = bindings.find(item.root);
            if (binding == bindings.end() || residents.contains(item.root) || enrollment_errors.contains(item.root)) continue;
            LocalProjectRequest request;
            request.root = item.root;
            request.maintenance_root_identity = binding->second.first;
            request.maintenance_workspace_identity = binding->second.second;
            try { prepare_resident(request, item.snapshot, ReaderDemand::background, item.revision); }
            catch (const Error&) { /* normal admission owns the failure */ }
        }
    }

    // Neither progress nor an early worker reply can qualify a project.
    void try_preload(RefreshRun& run, const std::string& root) noexcept {
        try {
            const auto deferred = std::exchange(run.deferred_preload, std::nullopt);
            const auto active = active_workers();
            const auto reader = residents.find(root);
            const bool parked = reader != residents.end();
            if (parked && reader->second->unconfirmed()) return;
            const auto note = [&](std::string_view reason) { run.work["preload_decision"] = reason; };
            if (resident_memory_limited) return note("memory-pressure");
            if (refreshes.both_active() || active >= worker_limit ||
                project_blockers.contains(root) || enrollment_errors.contains(root) ||
                std::any_of(residents.begin(), residents.end(), [](const auto& entry) { return !entry.second->ready; }))
                return note("busy");
            const auto slot = parked ? PreloadSlot::occupied :
                run.retired_reader_last_used ? PreloadSlot::released : PreloadSlot::absent;
            const auto now = Clock::now();
            const bool waiting = std::any_of(connections.begin(), connections.end(), [&](const auto& c) {
                return c->admission_pending && !c->session_operation() && c->method != "status" &&
                    permits_waiting_preload(c->reader_retry, slot, residents.size() < resident_limit) &&
                    c->root.string() == root && c->deadline > now;
            });
            // A completed selection only advances an already planned replacement.
            // Do not promote its LRU age or compete with active requests.
            SelectionDemand demand;
            if (!waiting) {
                if (deferred) {
                    if (!deferred->available(now, slot, residents.size() < resident_limit)) return note("no-demand");
                    demand = deferred->demand;
                } else if (parked) {
                    if (reader->second->scope != Resident::Scope::replaced || !reader->second->request_id.empty())
                        return note("busy");
                    demand = reader->second->selection_demand;
                }
                if (!demand.recent(now)) return note("no-demand");
            }
            const auto& pressure = refreshes.pressure(now);
            if (const auto cpu = pressure.cpu(now)) run.work["preload_cpu_pct"] = *cpu;
            else run.work.erase("preload_cpu_pct");
            if (!waiting) {
                const auto reason = pressure.preload_reason(now, run.constrained || deferred.has_value());
                const bool busy = active != 0 || waiting_requests() != 0;
                if (!demand.permits_preload(now, !reason.empty(), busy)) {
                    if (!busy && !reason.empty() && DeferredPreload::in_window(run.stage))
                        run.deferred_preload = DeferredPreload::after_pressure(demand, now);
                    return note(reason.empty() ? "busy" : reason);
                }
            }
            if (!RefreshCapacity::sample().refusal(refreshes.rss(), run.peak).empty()) return note("capacity");
            prepare_resident(run.request, {}, waiting ? ReaderDemand::interactive : ReaderDemand::background, {}, true);
            const auto started = residents.find(root);
            if (started != residents.end() && started->second->unconfirmed())
                note(waiting ? "waiting" : deferred ? deferred->trigger(run.stage) : "recent-read");
            else note("not-started");
        } catch (...) {
            // Optional scheduling cannot turn a successful publication into
            // a failure. Normal reader admission remains available.
        }
    }

    // Either notification can arrive first. Never write two commands back to
    // back: the resident transport deliberately accepts one frame at a time.
    void confirm_preload(Resident& reader, const QualifiedProject& committed) {
        if (reader.preload != Resident::Preload::waiting || reader.snapshot != committed.snapshot ||
            committed.live_qualification.empty() || Clock::now() >= reader.deadline ||
            service_executable_identity(executable) != executable_id)
            throw Error("project-updating", "Publication changed before reader confirmation.");
        reader.process.send({{"kind", "published"}, {"snapshot", committed.snapshot},
            {"live_qualification", committed.live_qualification}}, Clock::now() + std::chrono::seconds(1));
        reader.confirmation = committed.live_qualification;
        reader.preload = Resident::Preload::confirmed;
    }

    void prepare_resident(const LocalProjectRequest& request, const std::string& snapshot, ReaderDemand demand,
                          std::optional<std::uint64_t> startup_revision = {}, bool preload = false) {
        const bool demanded = demand != ReaderDemand::background;
        const auto root = request.root.string();
        const auto found = residents.find(root);
        // After pressure, only demand warms new roots. Background checks still
        // observe/qualify every project without repeatedly undoing reclamation.
        if (found == residents.end() && resident_memory_limited && !demanded) return;
        auto last_used = Clock::now();
        if (found != residents.end()) {
            auto& pending = *found->second;
            if (pending.unconfirmed() && !preload && !startup_revision &&
                (pending.snapshot.empty() || pending.snapshot == snapshot)) {
                const auto committed = qualified.find(root);
                if (committed != qualified.end() && committed->second.snapshot == snapshot &&
                    committed->second.root_identity == request.maintenance_root_identity &&
                    committed->second.workspace_identity == request.maintenance_workspace_identity &&
                    !committed->second.live_qualification.empty() && Clock::now() < pending.deadline) {
                    try {
                        pending.snapshot = snapshot;
                        if (pending.preload == Resident::Preload::waiting)
                            confirm_preload(pending, committed->second);
                        return;
                    } catch (const Error&) { /* Start a normal reader below. */ }
                }
            }
            // A reader still warming the previous generation cannot satisfy
            // demand for the newly published one. Preserve pending deadlines.
            if (!preload && !pending.unconfirmed() &&
                pending.snapshot == snapshot && pending.scope == Resident::Scope::current) return;
            last_used = found->second->activity.last_used;
            discard_resident(root, "project-updating");
        } else if (auto* slot = refreshes.find(request.root); slot && slot->run->retired_reader_last_used) {
            last_used = *slot->run->retired_reader_last_used;
            // Consume the hint before launch. If this attempt fails, the
            // waiting client must take normal admission, not a preload loop.
            slot->run->retired_reader_last_used.reset();
        }
        if (residents.size() >= resident_limit) {
            if (!demanded) return;
            const auto cutoff = Clock::now() - kReaderDemandLifetime;
            auto victim = residents.end();
            for (auto it = residents.begin(); it != residents.end(); ++it) {
                if (!it->second->ready || !it->second->request_id.empty() ||
                    std::any_of(connections.begin(), connections.end(), [&](const auto& client) {
                        return client->admission_pending && client->root.string() == it->first;
                    })) continue;
                if (victim == residents.end() || it->second->activity.retention_key(cutoff) <
                    victim->second->activity.retention_key(cutoff)) victim = it;
            }
            if (victim == residents.end()) return;
            // A speculative status must not displace a recently used reader,
            // even when several applications probe different projects at once.
            if (demand == ReaderDemand::probe && victim->second->activity.retention_key(cutoff).first) return;
            residents.erase(victim);
            ++resident_evictions;
        }
        if (service_executable_identity(executable) != executable_id)
            throw Error("service-executable-changed", "Restart after replacing the native executable.");
        auto reader = std::make_unique<Resident>(executable);
        reader->snapshot = snapshot;
        reader->activity.last_used = demanded ? Clock::now() : last_used;
        Json payload{{"schema_version", "shin.local-resident.v1"}, {"version", SHIN_OBSERVER_VERSION},
            {"core_version", SHIN_VERSION}, {"root", root}, {"home", home.string()},
            {"root_identity", request.maintenance_root_identity}, {"workspace_identity", request.maintenance_workspace_identity}};
        if (preload) {
            reader->preload = Resident::Preload::reading;
            payload["preload"] = true;
            if (payload.dump().size() + 32 > request_limit) return;
        } else if (startup_revision) {
            reader->startup_revision = startup_revision;
            payload["startup"] = {{"snapshot", snapshot}, {"revision", *startup_revision}};
            if (payload.dump().size() + 1 > request_limit) return;
        } else if (const auto prior = qualified.find(root); prior != qualified.end() &&
            prior->second.snapshot == snapshot && !prior->second.live_qualification.empty()) {
            payload["live_qualification"] = prior->second.live_qualification;
            if (payload.dump().size() + 1 > request_limit) payload.erase("live_qualification");
        }
        if (payload.dump().size() + 32 <= request_limit) payload["retain_on_change"] = true;
        // A completed reader returns the helper even when the other opening
        // is still serial. A waiting startup may borrow it from its own
        // verification budget while one execution slot is still free.
        const bool waiting = startup_revision && std::ranges::any_of(connections, [&](const auto& client) {
            return client->root == request.root && client->method == "query" && client->admission_pending &&
                !client->done && Clock::now() < client->deadline;
        });
        if ((startup_revision || (demanded && payload.contains("live_qualification"))) && !resident_memory_limited &&
            refreshes.idle() && (waiting ? active_workers() < worker_limit : active_workers() == 0) &&
            std::ranges::all_of(residents, [&](const auto& entry) {
                const auto& other = *entry.second;
                return other.ready || (waiting && other.startup_revision && !other.opening_helper);
            }) && payload.dump().size() + 32 <= request_limit) {
            payload[startup_revision ? "parallel_cache" : "parallel_audit"] = true;
            reader->opening_helper = true;
        }
        reader->process.send(payload, Clock::now() + std::chrono::seconds(1));
        residents.emplace(root, std::move(reader));
    }

    // Freeze one group of peers present at this checkpoint. A previous
    // deferral must never lose priority to a later arrival. The resident
    // still owns its execution slot until it acknowledges the yield.
    bool yield_edit(Resident& reader, const std::string& root) const {
        if (reader.scope != Resident::Scope::selecting) return false;
        bool active = false, waiting = false;
        const auto now = Clock::now();
        for (const auto& client : connections) {
            if (client->done || client->root.string() != root || now >= client->deadline) continue;
            if (client->selecting() && client->request_id == reader.request_id)
                active = !client->deferred_edit;
            if (!client->admission_pending || !client->can_select(reader.snapshot)) continue;
            if (client->deferred_edit) return false;
            waiting = true;
        }
        if (!active || !waiting) return false;
        reader.selection_cutoff = admission_sequence;
        return true;
    }

    void poll_residents() {
        std::map<std::string, Error> remove;
        for (auto& [root, resident] : residents) {
            auto& reader = *resident;
            try {
                const auto output = reader.process.poll();
                if (output.frame) {
                    auto frame = parse_json(*output.frame);
                    const auto kind = frame.at("kind").get<std::string>();
                    if (kind == "preloaded" && frame.size() == 1 &&
                        (reader.preload == Resident::Preload::reading || reader.preload == Resident::Preload::warming_cache)) {
                        reader.preload = Resident::Preload::waiting;
                        if (!reader.snapshot.empty()) confirm_preload(reader, qualified.at(root));
                    } else if (kind == "ready" && !reader.ready && reader.request_id.empty()) {
                        reader.preparation = frame.at("preparation");
                        if (reader.preload == Resident::Preload::confirmed) {
                            const auto current = qualified.find(root);
                            if (current == qualified.end() || current->second.snapshot != reader.snapshot ||
                                current->second.live_qualification != reader.confirmation ||
                                !reader.preparation.value("live_checks_reused", false)) {
                                remove.try_emplace(root, "project-updating", "Publication changed during reader confirmation.");
                                continue;
                            }
                            reader.confirmation.clear();
                        }
                        if (reader.unconfirmed() ||
                            (reader.preload == Resident::Preload::confirmed) !=
                                reader.preparation.value("publication_preloaded", false) ||
                            reader.preparation.at("snapshot_id") != reader.snapshot) {
                            remove.try_emplace(root, "project-updating", "The reader opened a different generation.");
                            continue;
                        }
                        if (reader.startup_revision) {
                            const auto workspace = home / "projects" / digest(root);
                            const auto& identity = bindings.at(root);
                            const auto proof = string_field(frame, "startup_proof", 64);
                            if (proof.size() != 64 || proof.find_first_not_of("0123456789abcdef") != std::string::npos ||
                                !reader.preparation.value("startup_qualification", false) ||
                                require_local_project_active(workspace).revision != *reader.startup_revision ||
                                directory_identity(root) != identity.first || directory_identity(workspace, true) != identity.second)
                                throw Error("project-updating", "Startup qualification changed.");
                            qualified[root] = {identity.first, identity.second, reader.snapshot,
                                reader.preparation.value("source_coverage", Json()), proof, 0};
                            project_state(root, {{"phase", "current"}, {"ticks", 0}, {"publications", 0},
                                {"failures", 0}, {"refresh_authority", "private-bootstrap"},
                                {"last_result", {{"documentation_warnings",
                                    reader.preparation.value("documentation_warnings", 0)}}}});
                            reader.startup_revision.reset();
                        }
                        reader.preload = Resident::Preload::none;
                        reader.ready = true;
                        resident_errors.erase(root);
                        wake_admissions();
                    } else if (kind == "sources-changed" && reader.ready &&
                               reader.preparation.value("refresh_selection", false)) {
                        qualified.erase(root);
                        if (reader.scope == Resident::Scope::current) reader.scope = Resident::Scope::changed;
                        if (frame.contains("request_id")) {
                            if (reader.request_id.empty() || frame.at("request_id") != reader.request_id)
                                throw Error("resident-frame-invalid", "Changed source admission identity differs.");
                            for (auto& client : connections) {
                                if (!client->resident_pending || client->root.string() != root ||
                                    client->request_id != reader.request_id) continue;
                                client->executed = false;
                                client->resident_pending = false;
                                if (waiting_requests() >= waiting_limit) {
                                    client->output = failure(reader.request_id, "service-busy",
                                        "The bounded request waiting capacity is full.", admission_diagnostic("waiting-capacity")).dump() + '\n';
                                    record_result(*client, {{"error_code", "service-busy"}});
                                } else client->await_generation();
                            }
                            reader.finish_request();
                        }
                        wake_admissions();
                    } else if (kind == "edit-checkpoint" && frame.size() == 2 && reader.ready &&
                               !reader.request_id.empty() && frame.at("request_id") == reader.request_id &&
                               std::exchange(reader.edit_checkpoint, false)) {
                        reader.process.send(Json{{"request_id", reader.request_id}, {"yield", yield_edit(reader, root)}},
                                            Clock::now() + std::chrono::seconds(1));
                    } else if ((kind == "selection-pending" || kind == "selection-busy" ||
                                kind == "selection-deferred" || kind == "selection-interrupted") &&
                               reader.ready && !reader.request_id.empty() &&
                               frame.at("request_id") == reader.request_id) {
                        for (auto& client : connections) {
                            if (!client->selecting() || client->root.string() != root ||
                                client->request_id != reader.request_id) continue;
                            client->await_generation();
                            // No response was produced by either admission
                            // probe. Keep the original ticket and deadline.
                            if (kind == "selection-deferred") {
                                if (client->deferred_edit || client->admission_order > reader.selection_cutoff)
                                    throw Error("resident-frame-invalid", "Invalid edited source deferral.");
                                client->deferred_edit = true;
                                client->selection_attempted = false;
                            } else if (kind == "selection-busy" ||
                                       (kind == "selection-interrupted" && ++client->selection_interruptions <= 2)) {
                                // A notification burst can straddle both fences.
                                // Bound discarded audits even under continuous edits.
                                client->selection_attempted = false;
                                // Every selection needs this reader's publication
                                // lock and event stream. Share one backoff.
                                const auto now = Clock::now();
                                const auto interval = now - client->received < execution_wait_limit
                                    ? std::chrono::milliseconds(20) : std::chrono::milliseconds(100);
                                reader.selection_not_before = now + interval;
                            }
                        }
                        reader.finish_request();
                        wake_admissions();
                    } else if (kind == "response" && reader.ready && !reader.request_id.empty()) {
                        auto& response = frame.at("response");
                        if (response.at("request_id") != reader.request_id || response.at("schema_version") != "shin.local-rpc.v1")
                            throw Error("resident-frame-invalid", "Resident response identity differs.");
                        for (auto& client : connections) {
                            if (!client->resident_pending || client->root.string() != root || client->request_id != reader.request_id) continue;
                            const bool selected = client->selecting();
                            if (selected) {
                                if (Clock::now() >= client->deadline) {
                                    client->await_generation();
                                    continue;
                                }
                                client->executed = true;
                                if (!client->request_counted) ++telemetry.requests;
                            }
                            // A read-only request can lose its reader between the
                            // admission check and the final freshness fence. No
                            // result was delivered. Re-admit once, with the same
                            // snapshot, FIFO position, capacity and deadline.
                            // A same-sized save can reach the descriptor read before
                            // its change notification. Only automatic readers can
                            // requalify that source. Never downgrade the binding or
                            // repeat a request that has produced evidence.
                            const auto error = response.find("error");
                            const auto code = error != response.end() && error->is_object()
                                ? error->value("code", Json()) : Json();
                            const bool changed = code == "project-updating" ||
                                (code == "source-read-hash-mismatch" && reader.preparation.value("refresh_selection", false));
                            if (changed && client->reader_retry == ReaderRetry::none && !client->selection_attempted &&
                                (client->method == "query" || client->method == "read") &&
                                response.value("ok", Json()) == false && !response.contains("result") &&
                                frame.at("reusable") == false && Clock::now() < client->readiness_deadline() &&
                                waiting_requests() < waiting_limit) {
                                client->reader_retry = reader.preparation.value("refresh_selection", false)
                                    ? ReaderRetry::automatic : ReaderRetry::ordinary;
                                client->await_generation();
                                continue;
                            }
                            if (response.contains("result") && response.at("result").contains("work_performed")) {
                                auto& work = response.at("result").at("work_performed");
                                work["resident_cache_hit"] = !client->waited_for_resident;
                                work["resident_warmed"] = client->waited_for_resident;
                                if (client->diagnostic) {
                                    auto waits = wait_events(client->intervals.elapsed(Clock::now()));
                                    if (!waits.empty()) work["admission_wait_ms"] = std::move(waits);
                                }
                            }
                            client->output = response.dump() + '\n';
                            if (client->output.size() > response_limit) throw Error("resident-frame-invalid", "Resident response exceeds its bound.");
                            if (response.value("ok", false)) {
                                const auto served = Clock::now();
                                if (selected) reader.selection_demand.served(served);
                                if (client->method == "query" || client->method == "read" || client->method == "inspect")
                                    reader.activity.last_context = served;
                            }
                            client->resident_pending = false;
                            if (response.contains("result")) client->snapshot = response.at("result").value("snapshot_id", client->snapshot);
                            record_result(*client, frame.at("metric"));
                        }
                        reader.finish_request();
                        reader.activity.last_used = Clock::now();
                        wake_admissions();
                        if (!frame.at("reusable").get<bool>())
                            remove.try_emplace(root, "project-updating", "Project reader is preparing.");
                    } else if (kind == "invalidated" || kind == "preparation-failed") {
                        remove.insert_or_assign(root, Error(frame.value("code", "project-updating"),
                            "Project reader preparation requires attention.", frame.value("diagnostic", Json())));
                    } else throw Error("resident-frame-invalid", "Unexpected resident frame.");
                }
                // Both the snapshot and the cache copy must acknowledge the
                // command before we send another one. A missed hint is fine.
                if (!output.ended && reader.preload == Resident::Preload::waiting && !reader.cache_requested &&
                    reader.snapshot.empty() && !resident_memory_limited && !refreshes.both_active()) {
                    const auto* slot = refreshes.find(root);
                    if (slot && slot->run->stage.starts_with("qualification") &&
                        RefreshCapacity::sample().refusal(refreshes.rss(), slot->run->peak).empty()) {
                        reader.process.send({{"kind", "warm-cache"}}, Clock::now() + std::chrono::seconds(1));
                        reader.cache_requested = true;
                        reader.preload = Resident::Preload::warming_cache;
                    }
                }
                if (Clock::now() >= reader.drain_until)
                    remove.try_emplace(root, "project-updating", "Cancelled selection did not finish.");
                if (output.ended || (!reader.ready && Clock::now() >= reader.deadline))
                    remove.try_emplace(root, output.ended ? "resident-disconnected" : "resident-preparation-timeout",
                        "Project reader preparation did not complete.");
            } catch (const Error& error) {
                remove.insert_or_assign(root, Error(error.code == "service-disconnected" ? "resident-disconnected" : "resident-frame-invalid",
                    "Project reader response could not be verified."));
            } catch (...) { remove.insert_or_assign(root, Error("resident-frame-invalid", "Project reader response could not be verified.")); }
        }
        for (const auto& [root, error] : remove) {
            if (residents.at(root)->preload != Resident::Preload::none) {
                // Never expose a speculative failure as a project blocker.
                // Waiters keep their deadlines and retry normal admission.
                discard_resident(root, "project-updating");
                continue;
            }
            qualified.erase(root);
            if (residents.at(root)->startup_revision || error.code == "project-updating") {
                discard_resident(root, "project-updating");
                continue;
            }
            resident_errors.insert_or_assign(root, error);
            discard_resident(root, error.code, error.diagnostic);
        }
        // Only the post-swap transfer marks a reader replaced. Drain its
        // last request first. No more selections can use this process, even
        // if warming the replacement has to wait for a later request.
        std::erase_if(residents, [&](const auto& entry) {
            const auto& reader = *entry.second;
            if (reader.scope != Resident::Scope::replaced || !reader.request_id.empty()) return false;
            if (auto* slot = refreshes.find(entry.first)) {
                auto& run = *slot->run;
                run.retired_reader_last_used = reader.activity.last_used;
                if (reader.retiring_selection)
                    run.deferred_preload = DeferredPreload::after_selection(reader.selection_demand, Clock::now(), run.stage);
            }
            return true;
        });
    }

    std::size_t active_workers() const {
        // A disconnected selection still owns its execution slot until the
        // reader acknowledges it or is retired. Count workers, not sockets.
        std::size_t running = 0;
        for (const auto& [root, reader] : residents) {
            (void)root;
            running += !reader->request_id.empty();
            running += !reader->peer_id.empty();
        }
        const auto sessions = std::count_if(connections.begin(), connections.end(),
            [](const auto& client) { return client->session_worker != nullptr; });
        return static_cast<std::size_t>(running + sessions);
    }

    std::size_t waiting_requests() const {
        return static_cast<std::size_t>(std::count_if(connections.begin(), connections.end(),
            [](const auto& client) { return client->admission_pending || client->selecting(); }));
    }

    // A recovering root can retain one unexecuted query, even if several
    // requests were already queued when preparation failed. Keep the oldest
    // request's original deadline. Ordinary execution FIFO is independent.
    bool can_wait_for_retry(const Connection& client) const {
        if (!client.admission_pending && waiting_requests() >= waiting_limit) return false;
        return std::none_of(connections.begin(), connections.end(), [&](const auto& other) {
            return other->root == client.root && other->admission_order < client.admission_order &&
                other->admission_pending && other->method == "query" && !other->executed &&
                other->snapshot.empty();
        });
    }

    Json admission_diagnostic(const char* reason, std::chrono::milliseconds preparation_wait = admission_wait_limit) const {
        return {{"schema_version","shin.local-service-admission.v1"},{"reason",reason},{"execution_started",false},
            {"query_workers",active_workers()},{"max_query_workers",worker_limit},
            {"waiting_requests",waiting_requests()},{"max_waiting_requests",waiting_limit},
            {"wait_limit_ms",preparation_wait.count()},
            {"execution_wait_limit_ms",execution_wait_limit.count()}};
    }

    Json preparation_diagnostic(const Connection& client) {
        const bool current = qualified.contains(client.root.string());
        auto details = admission_diagnostic(current ? "reader-preparing" : "waiting-for-qualification",
                                            client.readiness_wait);
        details["context_qualified"] = current;
        if (!current) {
            if (const auto* slot = refreshes.find(client.root); slot && !slot->run->stage.empty()) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::now() - slot->run->started);
                if (elapsed <= LocalRefreshDeadline::operation_limit) {
                    details["active_refresh_stage"] = slot->run->stage;
                    details["refresh_elapsed_ms"] = elapsed.count();
                }
            }
        }
        const auto reader = residents.find(client.root.string());
        if (!current && client.method == "status" && reader != residents.end() &&
            reader->second->scope == Resident::Scope::selecting)
            details["verified_source_selection"] = true;
        return details;
    }

    void wait_for_admission(Connection& client, AdmissionWait reason, bool wait_for_ready) {
        if (!wait_for_ready)
            throw Error("service-busy","The reader or execution capacity is occupied. A useful query can wait briefly for admission.",
                admission_diagnostic(reason == AdmissionWait::project ? "project-executing" : "execution-capacity"));
        if (!client.admission_pending && waiting_requests() >= waiting_limit)
            throw Error("service-busy","The bounded request waiting capacity is full. Continue useful work and try a query later.",
                admission_diagnostic("waiting-capacity"));
        const auto now = Clock::now();
        const auto& root = client.root.string();
        auto preparing = AdmissionIntervals::qualification;
        if (reason == AdmissionWait::preparation) {
            if (qualified.contains(root))
                preparing = residents.contains(root) ? AdmissionIntervals::reader : AdmissionIntervals::capacity;
            else if (const auto* slot = refreshes.find(client.root);
                     (slot && (slot->run->stage == "publication" || slot->run->stage == "source-cache-transfer")) ||
                     (residents.contains(root) && residents.at(root)->scope == Resident::Scope::selecting))
                preparing = AdmissionIntervals::publication;
        }
        client.wait_for(reason, now, preparing);
        // A warming process has a registered readiness source. Both its ready
        // frame and retirement wake the queue. Keep the original deadline and
        // a sparse fallback for changes to project authority. Qualification,
        // selection, capacity and contention keep their shorter poll cadence.
        const auto opening = residents.find(root);
        const bool warming = reason == AdmissionWait::preparation && preparing == AdmissionIntervals::reader &&
            opening != residents.end() && !opening->second->ready && !opening->second->unconfirmed();
        const auto retry = warming ? execution_wait_limit : std::chrono::milliseconds(100);
        client.next_admission = std::min(client.deadline, now + retry);
    }

    void dispatch(Connection& client, const Json& request) {
        validate_request(request);
        if (request.contains("mcp_runtime") && request.at("mcp_runtime") != mcp_runtime)
            throw Error("mcp-service-runtime-mismatch", "The service does not belong to the verified installed MCP runtime. Complete the kit update; do not reconnect or re-enroll projects to bypass it.");
        if (client.capacity_refusal) {
            client.request_id = request.at("request_id");
            client.method = request.at("command");
            throw Error("service-busy", "The local service connection capacity is full. Try a useful query later.",
                        admission_diagnostic("connection-capacity"));
        }
        const auto id = request.at("request_id").get<std::string>();
        const auto command = request.at("command").get<std::string>();
        client.request_id = id;
        client.method = command;
        client.session_id = request.value("session_id", "");
        client.model_id = request.value("model_id", "");
        client.parent_request_id = request.value("parent_request_id", "");
        client.snapshot = request.at("snapshot").get<std::string>();
        if (!client.admission_pending) {
            client.readiness_wait = std::chrono::milliseconds(request.value("readiness_wait_ms", local_rpc::kMinQueryReadinessMs));
            client.selection_candidate = command == "query" || (command == "read" &&
                !request.at("path").get_ref<const std::string&>().empty() && request.at("record") == "");
        }
        if (command == "service-status" && request.contains("status_projection")) {
            const bool with_searches = request.at("status_projection") == "project-charts";
            auto value = reply(id);
            value["ok"] = true;
            value["result"] = {{"ok", true}, {"instance_id", instance_id},
                {"telemetry", {{"history", telemetry.retained_chart_history(with_searches)}}}};
            bound_local_service_status(value["result"]);
            client.output = value.dump() + '\n';
            return;
        }
        if (command == "service-status" || command == "service-stop") {
            auto value = reply(id);
            value["ok"] = true;
            value["result"] = {{"schema_version", "shin.local-service-status.v1"}, {"tool", "shin-ce"},
                {"version", SHIN_OBSERVER_VERSION}, {"core_version", SHIN_VERSION},
                {"ok", true}, {"command", command}, {"service_running", true},
                {"query_workers", active_workers()}, {"max_query_workers", worker_limit},
                {"waiting_requests", waiting_requests()}, {"max_waiting_requests", waiting_limit},
                {"admission_wait_limit_ms", std::chrono::duration_cast<std::chrono::milliseconds>(admission_wait_limit).count()},
                {"execution_wait_limit_ms",execution_wait_limit.count()},
                {"max_connections", connection_limit}, {"max_refusal_connections", refusal_limit}, {"projects", Json::array()},
                {"resident_projects", Json::array()}, {"max_resident_projects", resident_limit},
                {"max_registered_projects", kLocalServiceProjectLimit}, {"qualified_projects", Json::array()},
                {"resident_evictions", resident_evictions}, {"resident_warm_requests", resident_warm_requests},
                {"shared_read_pairs", shared_read_pairs},
                {"resident_retention_bytes", kResidentRetentionBytes}, {"resident_memory_evictions", resident_memory_evictions},
                {"resident_memory_limited", resident_memory_limited},
                {"resident_errors", Json::object()},
                {"enrollment_mode", registry_mode ? "registry" : "explicit"}, {"instance_id", instance_id},
                {"supervision", supervised ? local_service_manager() : "unmanaged"},
                {"registry_error", registry_error}, {"enrollment_errors", enrollment_errors},
                {"readiness_assessed", false}, {"stop_requested", command == "service-stop"}};
            for (const auto& [root, error] : resident_errors) value["result"]["resident_errors"][root] = error.code;
            for (const auto& root : initial_qualifications) {
                const auto failure = project_blockers.find(root);
                if (failure != project_blockers.end() && !enrollment_errors.contains(root))
                    value["result"]["enrollment_errors"][root] = failure->second.at("code");
            }
            // A stop acknowledgement must not depend on dashboard/history size.
            if (command == "service-status") {
                refreshes.status(value["result"]);
                value["result"]["telemetry"] = telemetry.snapshot();
                for (auto& project : value["result"]["telemetry"]["project_states"]) {
                    const auto& root = project.at("root").get_ref<const std::string&>();
                    const auto found = residents.find(root);
                    project["query_ready"] = found != residents.end() && found->second->current();
                    if (auto* slot = refreshes.find(root); slot && !slot->run->stage.empty())
                        project["active_refresh_stage"] = slot->run->stage;
                    const bool selecting = found != residents.end() && found->second->ready &&
                        found->second->scope == Resident::Scope::selecting && !project_blockers.contains(root) &&
                        !enrollment_errors.contains(root);
                    if (selecting) project["verified_source_selection"] = true;
                    if (project["query_ready"] == true && found->second->preparation.contains("reader_preparation"))
                        project["reader_preparation"] = found->second->preparation.at("reader_preparation");
                    const auto selected = qualified.find(root);
                    if (selected != qualified.end() && !selected->second.source_coverage.is_null())
                        project["source_coverage"] = selected->second.source_coverage;
                    project["query_phase"] = project.at("query_ready") == true ? "ready" :
                        selecting ? "verified-sources" :
                        (found == residents.end() && qualified.contains(root) ? "standby" : "preparing");
                    const auto error = resident_errors.find(root);
                    project["query_error_code"] = error == resident_errors.end() ? "" : error->second.code;
                    if (project.at("query_ready") == false && error != resident_errors.end() &&
                        error->second.code != "project-updating" && error->second.code != "resident-disconnected") {
                        project["active_issue"] = true;
                        project["error_code"] = error->second.code;
                        if (retryable_preparation(error->second.code) && !project_blockers.contains(root)) {
                            project["recovering"] = true;
                            project["next_action"] = "wait-for-background-refresh";
                        }
                        if (!error->second.diagnostic.is_null()) project["validation_diagnostic"] = error->second.diagnostic;
                    }
                    const auto blocker = project_blockers.find(root);
                    if (blocker != project_blockers.end()) {
                        project["active_issue"] = true;
                        project["error_code"] = blocker->second.at("code");
                        project["query_phase"] = "blocked";
                        project["validation_diagnostic"] = blocker->second.value("diagnostic", Json());
                    }
                }
            }
            for (const auto& [root, identities] : bindings) {
                (void)identities;
                value["result"]["projects"].push_back(root);
            }
            for (const auto& [root, reader] : residents) {
                const auto rss = reader->process.rss_bytes();
                auto preparation = reader->preparation;
                if (command == "service-stop" && preparation.is_object()) preparation.erase("reader_preparation");
                value["result"]["resident_projects"].push_back({{"root", root}, {"ready", reader->current()},
                    {"busy", !reader->request_id.empty()}, {"preparation", std::move(preparation)},
                    {"pid", reader->process.process_id()}, {"rss_bytes", rss ? Json(*rss) : Json(nullptr)}});
            }
            for (const auto& [root, project] : qualified)
                value["result"]["qualified_projects"].push_back({{"root", root}, {"snapshot_id", project.snapshot}});
            value["result"]["preparing_projects"] = Json::array();
            for (const auto& root : preparing_projects) value["result"]["preparing_projects"].push_back(root.string());
            if (command == "service-status") bound_local_service_status(value["result"]);
            client.output = value.dump() + '\n';
            if (client.output.size() > response_limit)
                throw Error("service-frame-too-large", "Local service status exceeds its response bound.");
            if (command == "service-stop") { client.stop_reply = true; stopping = true; }
            return;
        }
        const auto found = bindings.find(request.at("root").get<std::string>());
        if (found == bindings.end()) {
            const auto& root = request.at("root").get_ref<const std::string&>();
            // A request for a registered but still queued root may affect
            // scheduling only. No binding or source authority exists yet.
            if (command == "query" && preparing_projects.contains(root))
                qualification_requests.try_emplace(root, client.received + std::chrono::seconds(30));
            if (const auto error = enrollment_errors.find(root);
                error != enrollment_errors.end()) {
                if (const auto* advice = refresh_recovery(error->second))
                    throw Error(error->second, advice->message);
                throw Error(error->second, "Registered project preparation requires attention; inspect Shin Monitor.");
            }
            if (preparing_projects.contains(root))
                throw Error("project-updating", "Registered project context is being prepared.");
            throw Error("service-project-denied", "Project was not enrolled in this service.");
        }
        client.root = found->first; // Attribute only a validated, enrolled root.
        require_local_project_active(home / "projects" / digest(found->first));
        if (command == "query" && !client.admission_pending) {
            try {
                shin::context::validate_source_discovery_query_budget(request.at("query").get_ref<const std::string&>());
            } catch (const shin::context::CliError& error) {
                throw Error(error.code(), std::string(error.what()) + " " + error.remediation());
            }
        }
        if (service_executable_identity(executable) != executable_id)
            throw Error("service-executable-changed", "Restart the service after replacing the native executable.");
        if (const auto error = enrollment_errors.find(found->first); error != enrollment_errors.end())
            throw Error(error->second, "Project enrollment requires attention.");
        const auto reader_error = resident_errors.find(found->first);
        const bool reader_retryable = reader_error != resident_errors.end() &&
            retryable_preparation(reader_error->second.code);
        if (reader_error != resident_errors.end() && !reader_retryable &&
            reader_error->second.code != "project-updating" && reader_error->second.code != "resident-disconnected")
            throw reader_error->second;
        const auto blocker = project_blockers.find(found->first);
        if (blocker != project_blockers.end() || reader_retryable) {
            // A more recent project refusal takes precedence over a previous
            // warmup failure. A failed reader grants no serving authority.
            const auto& code = blocker != project_blockers.end()
                ? blocker->second.at("code").get_ref<const std::string&>() : reader_error->second.code;
            // Only a fresh query can ask to wait out a transient preparation failure.
            // Keep the blocker (and any original deadline) until the normal
            // watch qualifies. Status, snapshot reads and hard failures stay
            // immediate. A scheduling hint never starts or replays execution.
            if (retryable_preparation(code) && !client.executed &&
                client.snapshot.empty() && can_wait_for_retry(client)) {
                if (command == "query") {
                    wait_for_admission(client, AdmissionWait::preparation, true);
                    reader_requests.try_emplace(found->first, client.received + kReaderDemandLifetime);
                    client.waited_for_resident = true;
                    return;
                }
                if (command == "status" && !request.value("wait_for_ready", true)) {
                    // Only a bound, authorized route with available waiting
                    // capacity may advertise a query. A probe takes no slot.
                    record_result(client, {{"error_code", code}, {"readiness_pending", true}});
                    throw Error(code, "Verification is pending. One fresh query can wait for the automatic retry.",
                                preparation_diagnostic(client));
                }
            }
            if (blocker == project_blockers.end()) throw reader_error->second;
            throw Error(code, blocker->second.at("message"),
                        blocker->second.value("diagnostic", Json()));
        }
        const bool wait_for_ready = command != "status" || request.value("wait_for_ready",true);
        // During refresh, only requests that can use this reader compete
        // for its selection slot. A waiter for the next generation keeps
        // its original position as soon as a full reader is available.
        const bool session = client.session_operation();
        const auto has_predecessor = [&](const Resident* selection = nullptr, const Resident* joining = nullptr) {
            return std::any_of(connections.begin(), connections.end(), [&](const auto& other) {
                if (other.get() == &client || other->done || other->session_operation() != session ||
                    other->root != client.root) return false;
                if (other->resident_pending)
                    return !joining || other->request_id != joining->request_id;
                if (other->session_worker) return true;
                if (!other->admission_pending) return false;
                if (selection) {
                    if (!other->can_select(selection->snapshot)) return false;
                    // Only the group already waiting when the observer admitted
                    // this selection competes for the first pass. Later arrivals
                    // cannot starve an edited declaration.
                    if (client.admission_order <= selection->selection_cutoff &&
                        other->admission_order <= selection->selection_cutoff &&
                        client.deferred_edit != other->deferred_edit)
                        return !other->deferred_edit;
                }
                return other->admission_order < client.admission_order;
            });
        };
        if (session) {
            const auto current = qualified.find(found->first);
            if (current == qualified.end()) {
                qualification_requests.try_emplace(found->first, client.received + std::chrono::seconds(30));
                wait_for_admission(client, AdmissionWait::preparation, true);
                return;
            }
            // A second long-running session on a different project must not
            // consume the last execution slot. Reads can still use both.
            const bool session_busy = std::any_of(connections.begin(), connections.end(),
                [](const auto& other) { return other->session_worker != nullptr; });
            const bool predecessor = has_predecessor();
            if (predecessor || session_busy || active_workers() >= worker_limit) {
                wait_for_admission(client, predecessor ? AdmissionWait::project : AdmissionWait::capacity, true);
                return;
            }
            auto payload = request;
            payload.update({{"home", home.string()}, {"root_identity", found->second.first},
                {"workspace_identity", found->second.second}});
            // The worker independently reconstructs the audit identity. This
            // private hint can only save a repeated structural doctor pass.
            if (!current->second.live_qualification.empty())
                payload["live_qualification"] = current->second.live_qualification;
            client.session_snapshot = current->second.snapshot;
            auto worker = std::make_unique<LocalWorkerProcess>(executable, LocalWorkerRole::read);
            worker->send(payload, Clock::now() + std::chrono::seconds(1));
            client.worker_started = Clock::now();
            client.intervals.enter(AdmissionIntervals::none, client.worker_started);
            client.executed = true;
            if (client.admission_pending)
                client.wait_ms = std::chrono::duration<double, std::milli>(Clock::now() - client.received).count();
            client.session_worker = std::move(worker);
            client.deadline = client.received + std::chrono::seconds(30);
            client.admission_pending = false;
            ++telemetry.requests;
            return;
        }
        // A single selection attempt reserves a waiting slot until it can
        // deliver evidence. Like a normal read it also needs a worker slot.
        if (!client.admission_pending && waiting_requests() >= waiting_limit &&
            (!residents.contains(found->first) || !residents.at(found->first)->current()))
            throw Error("service-busy","The bounded request waiting capacity is full. Continue useful work and try a query later.",
                admission_diagnostic("waiting-capacity"));
        if (!residents.contains(found->first)) {
            const auto available = qualified.find(found->first);
            if (available != qualified.end()) {
                LocalProjectRequest prepare;
                prepare.root = found->first; prepare.home = home;
                prepare.maintenance_root_identity = available->second.root_identity;
                prepare.maintenance_workspace_identity = available->second.workspace_identity;
                prepare_resident(prepare, available->second.snapshot,
                                 wait_for_ready ? ReaderDemand::interactive : ReaderDemand::probe);
            }
        }
        const auto resident = residents.find(found->first);
        bool selection = resident != residents.end() && resident->second->ready &&
            resident->second->scope == Resident::Scope::selecting && client.can_select(resident->second->snapshot);
        if (selection && request.dump().size() + 32 > request_limit) {
            // This frame cannot carry the private hint. Do not let it hold
            // the selection queue while it waits for the full reader.
            client.selection_candidate = false;
            selection = false;
        }
        if (!selection && command == "read" && LocalEditIndex::token(client.snapshot))
            throw Error("source-snapshot-mismatch", "The edited file view has expired. Query the project again.");
        if (!selection && (resident == residents.end() || !resident->second->current())) {
            // Retain one bounded scheduling hint after a caller times out or
            // disconnects, so qualification can finish once another refresh ends.
            // The 100ms admission retries must not extend this lifetime.
            if (!qualified.contains(found->first)) {
                // A probe can prioritize qualification but cannot reserve a
                // future eviction after a refresh finishes.
                auto& hints = wait_for_ready ? reader_requests : qualification_requests;
                hints.try_emplace(found->first, client.received + kReaderDemandLifetime);
            }
            if (!wait_for_ready) {
                client.waited_for_resident = true;
                auto diagnostic = preparation_diagnostic(client);
                const bool standby = resident == residents.end() && qualified.contains(found->first);
                if (standby) diagnostic["reason"] = "reader-standby";
                record_result(client, {{"error_code", "project-updating"}, {"readiness_pending", true}});
                throw Error("project-updating", standby ?
                    "Project context is qualified. A query can start its reader on demand." :
                    "The project reader is preparing in the background. A useful query can wait briefly for readiness.",
                    diagnostic);
            }
            wait_for_admission(client,AdmissionWait::preparation,true);
            if (!client.waited_for_resident) ++resident_warm_requests;
            client.waited_for_resident = true;
            if (command != "status" && (resident == residents.end() ||
                (resident->second->scope == Resident::Scope::replaced && resident->second->request_id.empty()))) {
                if (const auto* slot = refreshes.find(client.root);
                    slot && (resident != residents.end() || slot->run->retired_reader_last_used))
                    try_preload(*slot->run, found->first);
            }
            return;
        }
        auto& reader = *resident->second;
        // A different project's completion can wake the queue early. Never
        // spin on the lock or delay a newly qualified full reader.
        if (selection && Clock::now() < reader.selection_not_before) {
            wait_for_admission(client, AdmissionWait::preparation, wait_for_ready);
            client.next_admission = reader.selection_not_before;
            return;
        }
        const auto generation = qualified.find(found->first);
        const bool shareable = !selection && reader.current() && !reader.unconfirmed() &&
            !client.selection_attempted && client.reader_retry == ReaderRetry::none &&
            (command == "query" || (command == "read" && client.snapshot == reader.snapshot)) &&
            generation != qualified.end() && generation->second.snapshot == reader.snapshot &&
            reader.preparation.value("refresh_selection", false);
        std::optional<Json> pair;
        if (shareable && reader.outgoing && reader.peer_id.empty() && id != reader.request_id &&
            !resident_memory_limited && active_workers() < worker_limit &&
            std::none_of(connections.begin(), connections.end(), [&](const auto& other) {
                return other->admission_pending && other->root != client.root && !other->done;
            })) {
            auto proposed = Json::array({reader.snapshot, *reader.outgoing, request});
            if (proposed.dump().size() + 1 <= request_limit) pair = std::move(proposed);
        }
        if (has_predecessor(selection ? &reader : nullptr, pair ? &reader : nullptr) ||
            (!pair && !reader.request_id.empty())) {
            wait_for_admission(client,AdmissionWait::project,wait_for_ready);
            return;
        }
        if (active_workers() >= worker_limit) {
            // A ready, idle reader can still be behind another project's
            // short status probe. Share the existing execution deadline
            // and FIFO slots. A probe never waits for its own busy reader
            // or for preparation, even if readiness changes in the queue.
            wait_for_admission(client, AdmissionWait::capacity, true);
            return;
        }
        auto frame = request;
        if (selection) frame["refresh_selection"] = true;
        if (selection && !reader.selection_inventory.empty()) {
            frame["selection_inventory"] = reader.selection_inventory;
            if (!reader.selection_edits.empty()) {
                frame["selection_edits"] = reader.selection_edits;
                if (frame.dump().size() + 1 > request_limit) frame.erase("selection_edits");
            }
            if (frame.dump().size() + 1 > request_limit) frame.erase("selection_inventory");
        }
        if (selection && frame.contains("selection_edits") && !client.deferred_edit &&
            client.admission_order <= reader.selection_cutoff &&
            std::any_of(connections.begin(), connections.end(), [&](const auto& other) {
                return other.get() != &client && !other->done && other->admission_pending &&
                    other->root == client.root && other->admission_order <= reader.selection_cutoff &&
                    other->can_select(reader.snapshot);
            })) {
            frame["defer_edit"] = true;
            if (frame.dump().size() + 1 > request_limit) frame.erase("defer_edit");
        } else if (selection && frame.contains("selection_edits") && !client.deferred_edit &&
                   frame.dump().size() + 32 <= request_limit) {
            frame["check_edit_waiters"] = true;
        }
        client.leave_contention(Clock::now());
        client.intervals.enter(AdmissionIntervals::none, Clock::now());
        try {
            if (shareable) reader.outgoing = pair ? std::move(*pair) : std::move(frame);
            else reader.process.send(frame, Clock::now() + std::chrono::seconds(1));
        }
        catch (...) { discard_resident(found->first, "resident-disconnected"); throw; }
        client.executed = !selection;
        if (selection) {
            client.selection_attempted = true;
            client.deadline = client.readiness_deadline();
        }
        if (client.admission_pending)
            client.wait_ms = std::chrono::duration<double, std::milli>(Clock::now() - client.received).count();
        if (pair) reader.peer_id = id;
        else reader.request_id = id;
        reader.edit_checkpoint = selection && frame.contains("check_edit_waiters");
        reader.activity.last_used = Clock::now();
        client.request_id = id;
        client.resident_pending = true;
        if (!selection && command != "status") {
            const auto result = qualified.find(found->first);
            if (result != qualified.end() && result->second.refresh_epoch &&
                !refreshes.retains(result->second.refresh_epoch))
                result->second.checkpoint_requested = true;
        }
        if (!selection) client.deadline = client.received + std::chrono::seconds(30);
        client.admission_pending = false;
        client.method = command;
        client.root = found->first;
        if (!selection && command != "status" && !std::exchange(client.request_counted, true)) ++telemetry.requests;
    }

    void process(Connection& client) {
        if (client.session_worker) {
            try {
                if (client.socket->input_or_closed()) {
                    record_result(client, {{"error_code", "client-disconnected"}});
                    client.session_worker.reset(); client.done = true; wake_admissions(); return;
                }
                if (Clock::now() >= client.deadline)
                    throw Error("service-timeout", "Session result could not be confirmed. Inspect saved state with shin_resume before replacing a checkpoint.");
                const auto output = client.session_worker->poll();
                if (output.frame) {
                    const auto response = parse_json(*output.frame);
                    const auto result = project_response(response, client.request_id);
                    if (result.value("root", Json()) != client.root.string() || result.value("command", Json()) != client.method)
                        throw Error("service-response-invalid", "Session response belongs to another project or operation.");
                    client.snapshot = result.value("snapshot_id", std::string{});
                    const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - client.worker_started).count();
                    client.output = response.dump() + '\n';
                    if (client.output.size() > response_limit)
                        throw Error("service-frame-too-large", "Session response exceeds its byte limit.");
                    record_result(client, local_worker_metric(response, elapsed, client.output.size()));
                    client.session_worker.reset(); wake_admissions();
                } else if (output.ended) {
                    throw Error("service-disconnected", "Session result could not be confirmed. Inspect saved state before replacing a checkpoint.");
                }
            } catch (const Error& error) {
                if (error.code == "project-updating") session_needs_refresh(client);
                client.output = failure(client.request_id, error.code, error.what(), error.diagnostic).dump() + '\n';
                record_result(client, {{"error_code", error.code}});
                client.session_worker.reset(); wake_admissions();
            } catch (const std::exception&) {
                client.output = failure(client.request_id, "service-response-invalid", "Session result could not be verified; inspect saved state before replacing it.").dump() + '\n';
                record_result(client, {{"error_code", "service-response-invalid"}});
                client.session_worker.reset(); wake_admissions();
            }
            if (client.session_worker) return;
            client.deadline = Clock::now() + std::chrono::seconds(1);
        }
        if (client.selecting() && Clock::now() >= client.deadline) {
            client.await_generation();
            discard_resident(client.root.string(), "project-updating");
        }
        if (client.admission_pending) {
            const bool expired = Clock::now() >= client.deadline;
            if (client.socket->input_or_closed() || expired) {
                client.wait_ms = std::chrono::duration<double, std::milli>(Clock::now() - client.received).count();
                const bool preparing = client.wait_reason == AdmissionWait::preparation;
                const auto code = expired ? (preparing ? "project-updating" : "service-busy") : "client-disconnected";
                client.admission_pending = false;
                if (!expired) {
                    record_result(client, {{"error_code",code}});
                    client.done = true; wake_admissions(); return;
                }
                const auto blocker = project_blockers.find(client.root.string());
                const auto reader_error = resident_errors.find(client.root.string());
                if (preparing && blocker != project_blockers.end()) {
                    const auto& error = blocker->second;
                    record_result(client, {{"error_code", error.at("code")}});
                    client.output = failure(client.request_id, error.at("code"), error.at("message"),
                                            error.value("diagnostic", Json())).dump() + '\n';
                } else if (preparing && reader_error != resident_errors.end() &&
                           retryable_preparation(reader_error->second.code)) {
                    const auto& error = reader_error->second;
                    record_result(client, {{"error_code", error.code}});
                    client.output = failure(client.request_id, error.code, error.what(), error.diagnostic).dump() + '\n';
                } else {
                    // Recording the request closes its last admission interval.
                    const auto last_wait = client.intervals.current();
                    record_result(client, {{"error_code",code}});
                    auto diagnostic = preparing ? preparation_diagnostic(client) :
                        admission_diagnostic(client.wait_reason == AdmissionWait::project ? "project-executing" :
                                             "execution-capacity", client.readiness_wait);
                    auto waits = wait_events(client.intervals.elapsed(Clock::now()));
                    // Report the phase that actually exhausted the deadline. An
                    // earlier capacity wait may have ended in a real warmup.
                    const bool no_slot = preparing && diagnostic.at("context_qualified") == true &&
                        last_wait == AdmissionIntervals::capacity && waits.contains("capacity");
                    if (no_slot) diagnostic["reason"] = "reader-capacity";
                    if (!waits.empty()) diagnostic["admission_wait_ms"] = std::move(waits);
                    const char* detail = !preparing ? "Execution remains occupied after bounded admission waiting." :
                        no_slot ? "The index is qualified. The wait for a free reader slot expired. Execution did not start." :
                        diagnostic.at("context_qualified") == true ?
                        "The index is qualified. The reader is still preparing. Execution did not start." :
                        "Background index qualification is still pending. Execution did not start.";
                    client.output = failure(client.request_id, code, std::string(detail) + refresh_retry_advice,
                                            diagnostic).dump() + '\n';
                }
                client.deadline = Clock::now() + std::chrono::seconds(1); // Flush explicit refusal.
            } else {
                if (Clock::now() < client.next_admission) return;
                ++client.admission_retries;
                try { dispatch(client, parse_json(client.input)); }
                catch (const Error& error) {
                    client.admission_pending = false;
                    client.output = failure(client.request_id, error.code, error.what(), error.diagnostic).dump() + '\n';
                } catch (const std::exception&) {
                    client.admission_pending = false;
                    client.output = failure(client.request_id, "service-request-failed", "Cannot prepare the requested project reader.").dump() + '\n';
                }
                if (client.admission_pending || client.resident_pending || client.session_worker) return;
                client.wait_ms = std::chrono::duration<double, std::milli>(Clock::now() - client.received).count();
                record_result(client, {{"error_code", parse_json(client.output).at("error").at("code")}});
            }
        }
        if (client.resident_pending) {
            if (client.socket->input_or_closed() || Clock::now() >= client.deadline) {
                // A nonblocking selection can be returning "busy" as its peer
                // leaves. Retire the socket immediately but let that one frame
                // drain. No new dispatch can use this reader until its matching
                // reply has been consumed. Never extend the original deadline.
                const auto reader = residents.find(client.root.string());
                if (reader != residents.end() && reader->second->owns(client.request_id) &&
                    (client.selecting() || !reader->second->peer_id.empty()) && Clock::now() < client.deadline) {
                    const auto until = client.selecting() ? std::min(client.deadline, Clock::now() + execution_wait_limit)
                                                         : client.deadline;
                    reader->second->drain_until = std::min(reader->second->drain_until, until);
                    // A selection is still in admission. Account it before
                    // detaching, without charging an executing peer for it.
                    client.account_selection_wait();
                    client.resident_pending = false;
                    record_result(client, {{"error_code", "client-disconnected"}});
                    client.done = true;
                    return;
                }
                discard_resident(client.root.string(), Clock::now() >= client.deadline ? "service-timeout" : "client-disconnected");
                client.done = true;
            }
            return;
        }

        if (Clock::now() >= client.deadline) {
            if (client.output.empty() && !client.reply_sent)
                record_result(client, {{"error_code", "service-input-timeout"}});
            client.done = true;
            return;
        }
        if (client.reply_sent) {
            try { client.done = client.socket->reply_consumed(); }
            catch (const Error&) { client.done = true; }
            return;
        }
        if (client.output.empty()) {
            std::optional<std::string> bytes;
            try { bytes = client.socket->read(Clock::now()); }
            catch (const Error&) { client.done = true; return; }
            if (!bytes) return;
            if (bytes->empty()) { client.done = true; return; }
            client.input += *bytes;
            std::string id;
            try {
                if (client.input.size() > request_limit) throw Error("service-frame-too-large", "Request exceeds 8192 bytes.");
                const auto end = client.input.find('\n');
                if (end == std::string::npos) return;
                if (end != client.input.size() - 1) throw Error("service-frame-invalid", "Only one request per connection is supported.");
                const auto request = parse_json(client.input);
                client.received = Clock::now();
                client.admission_order = ++admission_sequence;
                client.diagnostic = request.is_object() && request.value("diagnostic", Json(false)) == true;
                if (request.is_object() && request.contains("request_id") && request.at("request_id").is_string())
                    id = string_field(request, "request_id", 96);
                dispatch(client, request);
            } catch (const Error& error) {
                record_result(client, {{"error_code", error.code}});
                client.output = failure(id, error.code, error.what(), error.diagnostic).dump() + '\n';
            } catch (const std::exception&) {
                record_result(client, {{"error_code", "service-request-failed"}});
                client.output = failure(id, "service-request-failed", "Local request could not be admitted.").dump() + '\n';
            }
        }
        if (!client.output.empty()) {
            try {
                const auto count = client.socket->write(client.output);
                if (count) {
                    if (!*count) { client.done = true; return; }
                    client.output.erase(0, *count);
                }
                if (client.output.empty()) {
                    client.reply_sent = true;
                    client.done = client.socket->reply_consumed();
                }
            } catch (const Error&) { client.done = true; }
        }
    }

    fs::path home, directory, executable;
    std::uint64_t shared_read_pairs = 0;
    Json mcp_runtime = nullptr;
    std::string executable_id;
    // Reverse destruction order keeps the endpoint until all workers have
    // exited, and keeps its ownership lock through endpoint removal.
    std::unique_ptr<StateStore> owner;
    std::unique_ptr<ServiceEndpoint> endpoint;
    std::map<std::string, std::pair<std::string, std::string>> bindings;
    std::vector<std::unique_ptr<Connection>> connections;
    bool registry_mode;
    bool supervised;
    LocalCoordinator& events;
    std::string instance_id = digest(std::to_string(service_process_id()) + ":" + std::to_string(Clock::now().time_since_epoch().count()));
    std::string registry_error;
    std::map<std::string, std::string> enrollment_errors;
    std::map<std::string, std::unique_ptr<Resident>> residents;
    std::map<std::string, QualifiedProject> qualified;
    std::map<std::string, Clock::time_point> reader_requests;
    std::map<std::string, Clock::time_point> qualification_requests;
    std::uint64_t admission_sequence = 0;
    std::uint64_t resident_evictions = 0, resident_warm_requests = 0, resident_memory_evictions = 0;
    bool resident_memory_limited = false;
    Clock::time_point next_memory_check{};

    void trim_resident_memory() {
        const auto now = Clock::now();
        if (now < next_memory_check) return;
        next_memory_check = now + std::chrono::seconds(1);
        std::vector<std::string> roots;
        std::vector<ResidentRetentionSample> samples;
        for (const auto& [root, reader] : residents) {
            const bool pending = std::any_of(connections.begin(), connections.end(), [&](const auto& client) {
                return client->admission_pending && client->root.string() == root;
            });
            roots.push_back(root);
            samples.push_back({reader->process.rss_bytes(), reader->ready && reader->request_id.empty() && !pending,
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - reader->activity.last_used).count())});
        }
        while (const auto victim = resident_memory_victim(samples)) {
            residents.erase(roots[*victim]);
            samples[*victim] = {0, false, 0};
            ++resident_evictions;
            ++resident_memory_evictions;
            resident_memory_limited = true;
        }
    }
    std::map<std::string, Error> resident_errors;
    std::map<std::string, Json> project_blockers;
    LocalRefreshPool refreshes;
};
} // namespace

fs::path local_service_directory(const fs::path& input) {
    const auto home = fs::absolute(input).lexically_normal();
    if (fs::canonical(home) != home) throw Error("unsafe-home", "Service home must have no symlink components.");
    (void)directory_identity(home, true);
    return home / "service";
}
void service_write(ServiceChannel& channel, const std::string& bytes, ServiceDeadline deadline, const ServiceCancelled& cancelled) {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        require_not_cancelled(cancelled);
        if (Clock::now() >= deadline) throw Error("service-timeout", "Local send deadline expired.");
        const auto count = channel.write(std::string_view(bytes).substr(sent));
        if (count) {
            if (!*count) throw Error("service-disconnected", "Local write made no progress.");
            sent += *count;
        } else channel.wait_write(std::min(deadline, Clock::now() + std::chrono::milliseconds(20)));
    }
}
std::string service_read(ServiceChannel& channel, std::size_t limit, ServiceDeadline deadline, const ServiceCancelled& cancelled) {
    std::string result;
    for (;;) {
        require_not_cancelled(cancelled);
        if (Clock::now() >= deadline) throw Error("service-timeout", "Local read deadline expired.");
        const auto bytes = channel.read(std::min(deadline, Clock::now() + std::chrono::milliseconds(20)));
        if (!bytes) continue;
        if (bytes->empty()) throw Error("service-disconnected", "Local reply ended before its frame.");
        result += *bytes;
        if (result.size() > limit) throw Error("service-frame-too-large", "Local frame exceeds its byte limit.");
        const auto end = result.find('\n');
        if (end == std::string::npos) continue;
        if (end + 1 != result.size()) throw Error("service-frame-invalid", "Only one frame is allowed.");
        result.pop_back(); return result;
    }
}

Json serve_local_projects(const LocalProjectRequest& request, const std::vector<fs::path>& roots,
                          const fs::path& executable, const std::function<bool()>& stopped, bool registered, bool supervised,
                          const std::function<void()>& started, const Json& usage_sources, LocalCoordinator* coordinator) {
    const auto reaping = service_reaping();
    if (roots.size() > kLocalServiceProjectLimit || (registered && registered_local_projects(request.home).size() > kLocalServiceProjectLimit))
        throw Error("registry-capacity", "This local service supports at most sixteen enrolled projects.");
    if (registered && !roots.empty())
        throw Error("registry-unavailable", "Registered service does not accept explicit roots.");
    check_local_service_supervision(request, executable, supervised);
    auto owned_coordinator = coordinator ? nullptr : std::make_unique<LocalCoordinator>();
    auto& events = coordinator ? *coordinator : *owned_coordinator;
    Service service(request, roots, executable, registered, supervised, events);
    if (started) started();
    std::jthread storage_maintenance([home = request.home](std::stop_token stop) {
        std::mutex mutex;
        std::condition_variable_any wake;
        std::unique_lock lock(mutex);
        while (!stop.stop_requested()) {
            automatic_local_storage(home);
            wake.wait_for(lock, stop, std::chrono::minutes(5), [] { return false; });
        }
    });
    std::jthread usage_collection;
    if (registered && !usage_sources.is_null())
        usage_collection = std::jthread([&request, &usage_sources](std::stop_token stop) {
            try { watch_registered_model_usage(request.home, usage_sources, stop); }
            catch (...) { return; } // A stopped collector leaves a visibly stale snapshot, never a crashed service.
        });
    LocalEnrollmentHooks enrollment;
    enrollment.start_reader = [&](const auto& project, const auto& snapshot, auto revision) {
        service.queue_startup(project, snapshot, revision);
    };
    enrollment.reader_starting = [&](const auto& root) { return service.reader_starting(root); };
    enrollment.removed = [&](const auto& root) { service.retire_project(root); };
    enrollment.preparing = [&](const auto& root, bool active) {
        if (active) {
            service.preparing_projects.insert(root);
            service.project_state(root, {{"phase", "starting"}, {"ticks", 0}, {"publications", 0}, {"failures", 0},
                {"refresh_authority", "unqualified"}});
        }
        else service.preparing_projects.erase(root);
    };
    if (registered) {
        enrollment.read = [&] { service.retire_detached_errors(); return registered_local_projects(request.home); };
        enrollment.report = [&](const auto& project, const auto& error, unsigned delay) {
            service.enrollment_result(project, error, delay);
        };
    }
    auto result = run_local_watch_loop(request, roots, 0, [&] { return service.stopping || stopped(); },
                                      [&] { service.poll(); }, enrollment,
                                      [&](const auto& root, const auto& state) { service.project_state(root, state); },
                                      [&](const auto& project) { return service.admit_explicit(project, stopped); },
                                      [&] { return service.reader_demand(); }, &events,
                                      [&](auto deadline) { service.wait(deadline); }, &service);
    service.drain_stop_replies();
    result["command"] = "serve";
    result["service_stopped"] = true;
    result["stop_requested"] = service.stopping;
    result["undelivered_stop_replies"] = service.undelivered_stop_replies;
    result["service_protocol"] = "shin.local-rpc.v1";
    if (result.contains("scheduler")) result["scheduler"]["query_transport"] = service_transport();
    return result;
}

std::unique_ptr<StateStore> lock_local_service_control(const fs::path& home) {
    const auto start_directory = fs::absolute(home).lexically_normal() / "service-start";
    ensure_private_directory(start_directory);
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    std::unique_ptr<StateStore> starter;
    while (!starter) {
        try { starter = std::make_unique<StateStore>(start_directory, true); }
        catch (const Error& error) {
            if (error.code != "writer-busy" || Clock::now() >= deadline) throw;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    return starter;
}

Json stop_local_service(const fs::path& home) {
    const auto control = lock_local_service_control(home);
    LocalProjectRequest request;
    request.command = "service-stop";
    request.home = home;
    auto reply = request_local_service(request);
    // The RPC acknowledges acceptance before the service drains its workers.
    // Serialize a local restart or profile change through that entire drain.
    // A supervisor can replace its child independently of this control lock.
    if (reply.value("stop_requested", false) && reply.value("supervision", "") == "unmanaged") {
        const StateStore service(local_service_directory(home), false);
        const auto deadline = Clock::now() + std::chrono::seconds(10);
        while (service.writer_present()) {
            if (Clock::now() >= deadline)
                throw Error("service-stop-timeout", "Stop was accepted but the local service still owns its lock.");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    return reply;
}

Json start_local_service(const LocalProjectRequest& input, const fs::path& executable) {
    // An OS-managed child bootstraps its own registry and startup lock. Do not
    // hold that lock while waiting for it, or first-run startup deadlocks.
    const auto managed = start_installed_local_service(input, executable);
    const auto projects = registered_local_projects(input.home);
    if (projects.size() > kLocalServiceProjectLimit) throw Error("registry-capacity", "This local service supports at most sixteen enrolled projects.");
    auto control = input;
    control.home = fs::absolute(input.home).lexically_normal();
    control.command = "service-status";
    const auto admitted_start = [&](Json status) {
        if (input.command != "service-start") return status;
        const bool started = status.at("started");
        // Socket availability precedes registry admission. An explicit restart
        // must settle enrollment before a caller's first project request.
        std::vector<fs::path> roots;
        roots.reserve(projects.size());
        for (const auto& project : projects) roots.push_back(project.root);
        LocalStartupAdmission admission(std::move(roots), resident_limit);
        while (!admission.observe(status)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            try { status = request_local_service(control, [&] { return admission.expired(); }); }
            catch (const Error& error) {
                // Cancellation of this bounded wait is a startup timeout, not
                // a user cancellation or a failed project validation.
                if (error.code == "service-request-cancelled" && admission.expired()) LocalStartupAdmission::timeout();
                throw;
            }
        }
        status["started"] = started;
        status.erase("telemetry"); // Startup acknowledgement is not a dashboard/history response.
        return status;
    };
    if (managed) return admitted_start(*managed);
    const auto starter = lock_local_service_control(control.home);
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    const auto probe = [&] { return request_local_service(control, [&] { return Clock::now() >= deadline; }); };
    const auto require_registry = [](const Json& result) {
        if (result.value("enrollment_mode", "") != "registry")
            throw Error("service-mode-conflict", "An explicit-root service is running; stop it deliberately before registered startup.");
    };
    const auto compatible = [&](Json result, bool started) {
        require_registry(result);
        result["started"] = started;
        return admitted_start(std::move(result));
    };
    try { return compatible(probe(), false); }
    catch (const Error& error) {
        if (error.code != "service-unavailable" && error.code != "service-socket-unsafe" && error.code != "unsafe-directory") throw;
        // A missing endpoint is normal. A live service lock or any unsafe path
        // must not cause a second instance or silent endpoint replacement.
        const auto directory = local_service_directory(control.home);
        if (fs::exists(directory)) {
            StateStore owner(directory, false);
            if (owner.writer_present()) throw Error("service-unavailable", "The existing service owns its lock but is not responding.");
            check_stale_service_endpoint(control.home);
        }
    }
    const auto reaping = service_reaping();
    auto child = launch_service(fs::canonical(executable), control.home);
    while (Clock::now() < deadline) {
        if (child->exited())
            throw Error("service-start-failed", "Native service exited during startup; review registry and project bindings.");
        if (auto status = probe_starting_service(probe)) {
            require_registry(*status);
            child->release();
            return compatible(std::move(*status), true);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    throw Error("service-start-timeout", "Native service did not become available within its startup deadline.");
}

Json initialize_local_service(const LocalProjectRequest& input, const fs::path& executable) {
    const auto retry_until = Clock::now() + std::chrono::seconds(5);
    Json result;
    for (;;) {
        try { result = local_project(input); break; }
        catch (const Error& error) {
            if (error.code != "writer-busy" || Clock::now() >= retry_until) throw;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    if (result.at("ok") != true) return result;
    auto request = input;
    request.root = result.at("root").get<std::string>();
    try {
        const auto workspace = request.home / "projects" / digest(request.root.string());
        const auto lifecycle = require_local_project_active(workspace);
        enroll_local_project(request);
        if (input.maintenance_progress) {
            try { input.maintenance_progress("starting-service"); } catch (...) { /* Presentation only. */ }
        }
        auto status = start_local_service(request, executable);
        result["daemon_started"] = status.at("started");
        request.command = "service-status";
        if (input.maintenance_progress) {
            try { input.maintenance_progress("checking-connection"); } catch (...) { /* Presentation only. */ }
        }
        const auto deadline = Clock::now() + std::chrono::seconds(60);
        for (;;) {
            result["service"] = status;
            // Initialization reports admission, not the growing dashboard history.
            // Keep telemetry on service-status so a successful init stays bounded.
            result["service"].erase("telemetry");
            if (resident_ready(status, request.root)) {
                result["service_enrolled"] = true;
                if (result.value("binding_kind", "") != "existing-route") result["refresh_management"] = "local-service";
                return result;
            }
            if (status.at("enrollment_errors").contains(request.root.string())) {
                const auto code = status.at("enrollment_errors").at(request.root.string()).get<std::string>();
                // Registry polling can retain a detached phase or a controller
                // lock refusal while this initializer prepares the binding.
                // Wait only for the same activation; local readiness is not admission.
                const bool pending = code == "project-detached" || code == "writer-busy" || code == "project-busy";
                if (!pending || local_project_lifecycle(workspace) != lifecycle)
                    throw Error("service-enrollment-failed", "Service rejected project enrollment: " + code);
            }
            if (Clock::now() >= deadline) throw Error("service-enrollment-timeout", "Project enrollment remains pending; inspect service-status.");
            if (std::find(status.at("projects").begin(), status.at("projects").end(), Json(request.root.string())) != status.at("projects").end()) {
                auto wanted = request;
                wanted.command = "status";
                try { (void)request_local_service(wanted, [&] { return Clock::now() >= deadline; }); }
                catch (const Error& error) {
                    // A repeated initializer may have held the writer while the
                    // watcher checked it. Let normal backoff requalify it within
                    // this admission deadline; local readiness is not admission.
                    // A status probe can also see an earlier detach while the
                    // watcher is reconciling this same activation.
                    const bool stale_detach = error.code == "project-detached" &&
                        local_project_lifecycle(workspace) == lifecycle;
                    if (!stale_detach && error.code != "project-updating" && error.code != "project-busy" &&
                        error.code != "service-busy" && error.code != "writer-busy") throw;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            status = request_local_service(request, [&] { return Clock::now() >= deadline; });
        }
    } catch (const Error& error) {
        result["ok"] = false;
        result["service_enrolled"] = false;
        result["service"]["error"] = {{"code", error.code}, {"message", error.what()}};
        result["next_action"] = "review-service-startup";
        return result;
    }
}

Json detach_local_service(const LocalProjectRequest& input) {
    auto request = input;
    request.root = fs::canonical(input.root);
    request.home = fs::absolute(input.home).lexically_normal();
    const auto workspace = request.home / "projects" / digest(request.root.string());
    // Detach never creates a home or binding and never stops the shared service.
    (void)directory_identity(workspace, true);
    request.command = "_detach";
    const auto deadline = Clock::now() + std::chrono::seconds(65);
    for (;;) {
        try { (void)local_project(request); break; }
        catch (const Error& error) {
            if (error.code != "writer-busy" || Clock::now() >= deadline) throw;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    for (;;) {
        if (Clock::now() >= deadline)
            throw Error("detach-pending", "Project is fenced; retry detach to confirm controller shutdown. Data is preserved.");
        auto control = request;
        control.command = "service-status";
        bool retired = false;
        try {
            const auto status = request_local_service(control);
            retired = std::none_of(status.at("projects").begin(), status.at("projects").end(),
                [&](const auto& root) { return root == request.root.string(); }) &&
                std::none_of(status.at("preparing_projects").begin(), status.at("preparing_projects").end(),
                [&](const auto& root) { return root == request.root.string(); });
        } catch (const Error& error) {
            if (error.code != "service-unavailable" && error.code != "unsafe-directory") throw;
            const auto directory = local_service_directory(request.home);
            retired = !fs::exists(fs::symlink_status(directory)) || !StateStore(directory, false).writer_present();
        }
        if (retired) {
            request.command = "_detach-complete";
            try { return local_project(request); }
            catch (const Error& error) {
                if (error.code != "writer-busy" && error.code != "project-busy") throw;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

} // namespace shin::observer
