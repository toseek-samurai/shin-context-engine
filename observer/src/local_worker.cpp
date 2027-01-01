#include "shin/observer/local_worker.h"
#include "shin/observer/local_worker_process.h"
#include "shin/observer/local_service.h"
#include "local_sessions.h"
#include "local_edit_index.h"
#include "local_read_pair.h"
#include "local_wait_events.h"
#include "shin/observer/local_service_platform.h"
#include "shin/observer/local_rpc.h"
#include "shin/observer/local_query.h"
#include "shin/observer/local_registry.h"
#include "local_refresh_session.h"
#include "local_refresh_deadline.h"
#include "local_refresh_policy.h"
#include "shin/observer/local_refresh_stages.h"
#include "context_internal.h"
#include <chrono>
#include <atomic>
#include <future>
#include <thread>
#include <utility>
#include <set>

namespace shin::observer {
namespace {
using Clock = std::chrono::steady_clock;
constexpr std::size_t response_limit = 128 * 1024;
class PreparationMeasurements {
public:
    void stage(const std::string& name) {
        if (!local_refresh_stage(name) && name != "admission" && name != "qualification" &&
            name != "preload-snapshot" && name != "preload-sources" && name != "preload-generation" &&
            name != "preload-graph" && name != "preload-cache" && name != "publication-wait" &&
            name != "reader-watch" && name != "reader-snapshot" && name != "reader-bindings" &&
            name != "reader-cache-join" && name != "reader-source-cache" && name != "reader-final-verification") return;
        finish_stage(); current_ = name;
    }
    Json finish() {
        finish_stage(); current_.clear();
        return {{"total_ms", std::chrono::duration<double, std::milli>(Clock::now() - started_).count()},
            {"phase_ms", phases_}, {"scope", "worker-start-through-qualified-reader"}};
    }
private:
    void finish_stage() {
        const auto now = Clock::now();
        if (!current_.empty()) phases_[current_] = phases_.value(current_, 0.0) +
            std::chrono::duration<double, std::milli>(now - stage_started_).count();
        stage_started_ = now;
    }
    Clock::time_point started_ = Clock::now(), stage_started_ = started_;
    std::string current_ = "worker-start";
    Json phases_ = Json::object();
};
void require_binding(const LocalProjectRequest& request, bool workspace_required = true) {
    if (!request.root.is_absolute() || !request.home.is_absolute() ||
        request.maintenance_root_identity.empty() || (workspace_required && request.maintenance_workspace_identity.empty()))
        throw Error("service-request-invalid", "Worker requires absolute roots and explicit directory identities.");
}
LocalLiveQualification live_qualification(const Json& payload) {
    LocalLiveQualification result;
    if (payload.contains("live_qualification")) {
        result.prior = local_rpc::string_field(payload, "live_qualification", 64);
        if (result.prior.size() != 64 || result.prior.find_first_not_of("0123456789abcdef") != std::string::npos)
            throw Error("service-request-invalid", "Invalid private qualification identity.");
    }
    return result;
}
}
Json request_local_worker(const LocalProjectRequest& request, const fs::path& executable,
                          const std::function<bool()>& cancelled) {
    if (cancelled && cancelled()) throw Error("service-request-cancelled", "Local request was cancelled.");
    const bool refresh = request.command == "_refresh";
    if (!refresh && request.command != "status" && request.command != "query" && request.command != "inspect" && request.command != "read")
        throw Error("service-method-denied", "Worker accepts project reads or internal refresh only.");
    const auto home = fs::canonical(request.home), root = fs::canonical(request.root);
    (void)directory_identity(home, true);
    const auto root_id = request.maintenance_root_identity.empty() ? directory_identity(root) : request.maintenance_root_identity;
    const auto workspace_id = request.maintenance_workspace_identity.empty() ?
        directory_identity(home / "projects" / digest(root.string()), true) : request.maintenance_workspace_identity;
    static std::atomic<std::uint64_t> serial{0};
    const auto id = digest(std::to_string(service_process_id()) + ":" + std::to_string(++serial) + ":" +
        std::to_string(Clock::now().time_since_epoch().count()));
    Json payload;
    if (refresh) payload = {{"schema_version", "shin.local-refresh.v1"}, {"version", SHIN_OBSERVER_VERSION},
        {"core_version", SHIN_VERSION}, {"root", root.string()}, {"home", home.string()},
        {"root_identity", root_id}, {"workspace_identity", workspace_id}, {"worktree", request.maintenance_worktree}};
    else {
        payload = local_rpc::reply(id);
        payload.update({{"command", request.command}, {"root", root.string()}, {"home", home.string()},
            {"root_identity", root_id}, {"workspace_identity", workspace_id}, {"query", request.query},
            {"path", request.path}, {"record", request.record}, {"snapshot", request.snapshot}});
        if (!request.source_range.is_null()) payload["range"] = request.source_range;
        if (!request.inspect_symbol.empty()) payload["symbol"] = request.inspect_symbol;
        if (!request.inspect_cursor.empty()) payload["cursor"] = request.inspect_cursor;
        if (!request.inspect_analysis.is_null()) payload["analysis"] = request.inspect_analysis;
    }
    if (refresh) payload["diagnostics"] = true;
    const auto reaping = service_reaping();
    LocalWorkerProcess child(executable, refresh ? LocalWorkerRole::refresh : LocalWorkerRole::read);
    child.send(payload, Clock::now() + std::chrono::seconds(2), cancelled);
    LocalRefreshDeadline budget;
    bool deadline_expired = false;
    const auto checked = [&] {
        if (cancelled && cancelled()) return true;
        deadline_expired = refresh && budget.expired();
        return deadline_expired;
    };
    std::function<void(const Json&)> progress;
    if (refresh) progress = [&](const Json& frame) {
            if (frame.value("kind", "") != "progress" || !frame.value("elapsed_ms", Json()).is_number()) return;
            const auto stage = frame.value("stage", "");
            if (budget.observe(stage, frame.at("elapsed_ms").get<double>()) && request.maintenance_progress)
                try { request.maintenance_progress(stage); } catch (...) { return; }
        };
    Json response;
    try { response = child.receive(refresh ? budget.operation_deadline() : Clock::now() + std::chrono::seconds(35), checked, progress); }
    catch (const Error& error) {
        if (refresh && (error.code == "service-timeout" || (deadline_expired && error.code == "service-request-cancelled")))
            throw Error("refresh-timeout", "Refresh stalled for 60 seconds in one stage or exceeded its 3-minute operation deadline.");
        throw;
    }
    child.stop();
    if (!refresh) return local_rpc::project_response(std::move(response), id);
    if (!response.is_object() || !response.contains("ok") || !response.at("ok").is_boolean())
        throw Error("refresh-worker-failed", "Invalid refresh worker response.");
    if (response.contains("error"))
        throw Error(response.at("error").at("code"), response.at("error").at("message"), response.at("error").value("diagnostic", Json()));
    return response;
}
Json qualify_local_project(const LocalProjectRequest& input, const fs::path& executable,
                          const std::function<bool()>& cancelled) {
    auto request = input; request.command = "status";
    request.query.clear(); request.path.clear(); request.record.clear(); request.snapshot.clear();
    return request_local_worker(request, executable, cancelled);
}
Json execute_local_worker_read(const Json& payload) {
    std::string id;
    Json response;
    try {
        auto input = payload;
        for (const auto* field : {"home", "root_identity", "workspace_identity"}) input.erase(field);
        const bool session = input.contains("command") &&
            (input.at("command") == "checkpoint" || input.at("command") == "resume");
        if (session) input.erase("live_qualification");
        local_rpc::validate_request(input);
        id = input.at("request_id").get<std::string>();
        LocalProjectRequest request;
        request.command = input.at("command");
        if (!session && !std::set<std::string>{"status", "query", "inspect", "read"}.contains(request.command))
            throw Error("service-method-denied", "Worker accepts project reads or explicit session operations.");
        request.root = input.at("root").get<std::string>();
        request.home = local_rpc::string_field(payload, "home", 4096);
        request.maintenance_root_identity = local_rpc::string_field(payload, "root_identity", 128);
        request.maintenance_workspace_identity = local_rpc::string_field(payload, "workspace_identity", 128);
        require_binding(request);
        request.query = input.at("query"); request.path = input.at("path");
        request.record = input.at("record"); request.snapshot = input.at("snapshot");
        request.source_range = input.value("range", Json());
        request.inspect_symbol = input.value("symbol", "");
        request.inspect_cursor = input.value("cursor", "");
        request.inspect_analysis = input.value("analysis", Json());
        local_session_fields(input, request);
        const auto command = request.command;
        std::shared_ptr<LocalQuerySession> prepared;
        PreparationMeasurements preparation;
        auto live = live_qualification(payload);
        if (session) {
            request.command = "status";
            request.prepare_session_only = true;
            request.live_qualification = &live;
            request.query_session = &prepared;
            request.maintenance_progress = [&](const std::string& stage) { preparation.stage(stage); };
        }
        response = local_rpc::reply(id);
        const auto generations = shin::context::generation_execution_count();
        const auto retry_until = Clock::now() + std::chrono::seconds(2);
        for (;;) {
            try { response["result"] = local_project(request); break; }
            catch (const Error& error) {
                if ((error.code != "project-busy" && error.code != "binding-changed") || Clock::now() >= retry_until) throw;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        if (session) {
            if (response.at("result").value("ok", false) != true || !prepared)
                throw Error("project-updating", "Project context is preparing; the session operation did not start.");
            request.command = command;
            auto measured = preparation.finish();
            measured["live_checks_reused"] = live.reused;
            request.maintenance_progress = {};
            const auto evaluation_start = Clock::now();
            response["result"] = prepared->execute(request);
            response["result"]["session_evaluation_ms"] =
                std::chrono::duration<double, std::milli>(Clock::now() - evaluation_start).count();
            response["result"]["session_preparation"] = measured;
            response["result"]["work_performed"] = {
                {"full_generations", shin::context::generation_execution_count() - generations}, {"session_worker", true},
                {"resident_hit", false}, {"source_reader_warmed", false}};
        }
        response["ok"] = response.at("result").at("ok");
    } catch (const Error& error) { response = local_rpc::failure(id, error.code, error.what(), error.diagnostic); }
    catch (const shin::context::CliError& error) { response = local_rpc::failure(id, error.code(), error.what(), error.diagnostic()); }
    catch (const std::exception&) { response = local_rpc::failure(id, "service-request-failed", "Native project request failed."); }
    if (response.dump().size() + 1 > response_limit)
        response = local_rpc::failure(id, "service-frame-too-large", "Native response exceeds its byte limit.");
    return response;
}
Json execute_local_worker_refresh(const Json& payload, const std::function<bool()>& stopped,
                                  const std::function<void(const Json&)>& progress,
                                  std::shared_ptr<LocalRefreshSession>* session) {
    Json result;
    try {
        if (!payload.is_object() ||
            payload.size() != 8u + payload.contains("diagnostics") + payload.contains("live_qualification") +
                payload.contains("requalify") + payload.contains("constrained") + payload.contains("change_pending") ||
            (payload.contains("change_pending") &&
                (payload.at("change_pending") != true || payload.contains("requalify"))) ||
            (payload.contains("constrained") && payload.at("constrained") != true) ||
            (payload.contains("requalify") && payload.at("requalify") != true) ||
            payload.value("schema_version", "") != "shin.local-refresh.v1" ||
            payload.value("version", "") != SHIN_OBSERVER_VERSION || payload.value("core_version", "") != SHIN_VERSION)
            throw Error("refresh-worker-failed", "Invalid refresh request identity.");
        const bool diagnostics = payload.value("diagnostics", false);
        if (payload.contains("diagnostics") && !payload.at("diagnostics").is_boolean())
            throw Error("refresh-worker-failed", "Invalid refresh diagnostics option.");
        LocalProjectRequest request;
        request.command = "_refresh";
        request.root = local_rpc::string_field(payload, "root", 4096);
        request.home = local_rpc::string_field(payload, "home", 4096);
        request.maintenance_root_identity = local_rpc::string_field(payload, "root_identity", 128);
        request.maintenance_workspace_identity = local_rpc::string_field(payload, "workspace_identity", 128);
        // First controller admission still verifies the persisted local binding;
        // its workspace identity is returned by that admission.
        require_binding(request, false);
        request.maintenance_worktree = local_rpc::string_field(payload, "worktree", 128);
        request.maintenance_change = payload.contains("change_pending");
        request.maintenance_stop = stopped;
        request.refresh_session = session;
        auto live = live_qualification(payload);
        // A known binding must re-establish observation before its fresh
        // audit. Losing the key here would select speculative first setup.
        if (session && *session && payload.contains("requalify")) (*session)->reset_for_reconciliation();
        if (diagnostics && session) request.live_qualification = &live;
        const auto started = Clock::now();
        std::size_t progress_count = 0;
        if (diagnostics) request.maintenance_progress = [&, started](const std::string& stage) {
            if (!progress || !local_refresh_stage(stage) || progress_count >= 32) return;
            ++progress_count;
            try {
                progress(Json{{"kind", "progress"}, {"stage", stage},
                    {"elapsed_ms", std::chrono::duration<double, std::milli>(Clock::now() - started).count()}});
            } catch (...) { return; /* Diagnostics cannot affect refresh authority. */ }
        };
        std::optional<shin::context::ScopedWorkerLimit> limit;
        if (payload.contains("constrained")) limit.emplace(RefreshPressure::constrained_workers);
        result = local_project(request);
        if (!live.selection_inventory.empty() && result.value("ok", false) && result.value("phase", "") == "coalescing") {
            result["selection_inventory"] = live.selection_inventory;
            if (!live.selection_edits.empty()) result["selection_edits"] = live.selection_edits;
        }
        if (!live.verified.empty() && result.value("ok", false) && result.value("phase", "") == "current") {
            result["live_qualification"] = live.verified;
            result["refresh_work"]["live_checks_reused"] = live.reused;
        }
    } catch (const Error& error) { result = {{"ok", false}, {"error", error_json(error)}}; }
    catch (const shin::context::CliError& error) {
        result = {{"ok", false}, {"error", error_json(Error(error.code(), error.what(), error.diagnostic()))}};
    }
    catch (const std::exception&) { result = {{"ok", false}, {"error", {{"code", "refresh-worker-failed"}, {"message", "Native refresh failed."}}}}; }
    if (result.dump().size() + 1 > response_limit)
        result = {{"ok", false}, {"error", {{"code", "refresh-worker-failed"}, {"message", "Refresh response exceeds its bound."}}}};
    return result;
}
Json LocalRefreshWorker::execute(const Json& payload, const std::function<bool()>& stopped,
                                 const std::function<void(const Json&)>& progress) {
    if (!payload.is_object() || !payload.contains("root") || !payload.at("root").is_string() ||
        !payload.contains("home") || !payload.at("home").is_string())
        return execute_local_worker_refresh(payload, stopped, progress);
    const auto key = payload.at("home").get<std::string>() + '\n' + payload.at("root").get<std::string>();
    const auto evict_oldest = [&] {
        const auto oldest = std::min_element(sessions_.begin(), sessions_.end(),
            [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
        sessions_.erase(oldest);
    };
    // Keep the Core IO reserve available. The larger reserve for opening a new
    // monitor is checked separately when trying to admit an optional checkpoint.
    while (!sessions_.empty() && !local_refresh_descriptor_headroom(kRefreshActiveDescriptorReserve))
        evict_oldest();
    auto& entry = sessions_[key];
    entry.used = ++sequence_;
    const auto started = Clock::now();
    auto result = execute_local_worker_refresh(payload, stopped, progress, &entry.session);
    const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
    const bool hit = result.value("refresh_work", Json::object()).value("idle_checkpoint_hit", false);
    const auto* miss = entry.session ? entry.session->take_miss_reason() : "not-eligible";
    const auto observation_failure = entry.session ? entry.session->take_observation_failure() : std::string{};
    // A delivered change can invalidate the checkpoint and retire the
    // session below. Keep only the timings of checks that finished.
    const auto timings = entry.session ? entry.session->take_timings() : LocalRefreshSession::CheckpointTimings{};
    const char* dropped = entry.session ? entry.session->dropped() : nullptr;
    if (!result.value("ok", false) || result.value("phase", "") != "current") entry.session.reset();
    if (entry.session) {
        const auto weight = entry.session->weight();
        if (weight != 0) {
            auto& estimate = hit ? entry.idle_ms : entry.full_ms;
            estimate = estimate == 0 ? elapsed : 0.75 * estimate + 0.25 * elapsed;
        }
        const bool descriptor_pressure = !local_refresh_descriptor_headroom(kRefreshActiveDescriptorReserve);
        if (descriptor_pressure) dropped = "descriptor-budget";
        else if (weight > kRefreshCheckpointBytes) dropped = "metadata-budget";
        else if (weight != 0 && !hit) {
            std::size_t retained = weight;
            std::vector<Entry*> others;
            for (auto& [scope, value] : sessions_) {
                if (scope == key || !value.session || value.session->weight() == 0) continue;
                retained += value.session->weight();
                others.push_back(&value);
            }
            if (retained > kRefreshCheckpointBytes) {
                std::sort(others.begin(), others.end(), [](const Entry* a, const Entry* b) {
                    const auto value = [](const Entry* e) {
                        return e->saved_ms() / static_cast<double>(e->session->weight());
                    };
                    return std::pair{value(a), a->used} < std::pair{value(b), b->used};
                });
                double replaced_ms = 0;
                auto end = others.begin();
                while (retained > kRefreshCheckpointBytes && end != others.end()) {
                    retained -= (*end)->session->weight();
                    replaced_ms += (*end)->saved_ms();
                    ++end;
                }
                // A serial sweep must not evict the whole working set in turn.
                if (entry.saved_ms() > 1.1 * replaced_ms) {
                    for (auto it = others.begin(); it != end; ++it) (*it)->session.reset();
                } else dropped = "metadata-budget";
            }
        }
        if (descriptor_pressure) entry.session->reset_for_reconciliation();
        else if (dropped) entry.session.reset();
    }
    while (sessions_.size() > kLocalServiceProjectLimit) evict_oldest();
    // Optional diagnostics leave room inside the existing bounded refresh view.
    if ((result.value("ok", false) || !observation_failure.empty()) &&
        (!hit || dropped || payload.value("diagnostics", false)) && result.dump(2).size() + 288 <= 65536) {
        auto& work = result["refresh_work"];
        if (hit) work["worker_elapsed_ms"] = elapsed;
        work["idle_checkpoint_hit"] = hit;
        if (!hit) work["idle_checkpoint_miss"] = miss;
        if (!observation_failure.empty()) work["idle_observation_failure"] = observation_failure;
        if (dropped) work["idle_checkpoint_dropped"] = dropped;
        if (!hit && timings.open) {
            const auto bytes = result.dump(2).size();
            if (bytes + 224 <= 65536) timings.append_to(work, 65536 - bytes);
        }
    }
    return result;
}
Json local_worker_metric(const Json& response, double duration_ms, std::size_t response_bytes) {
    const auto code = response.contains("error") ? response.at("error").value("code", "request-failed") :
        response.at("ok") == true ? "" : "result-not-ok";
    return {{"schema_version", "shin.worker-metric.v1"}, {"ok", response.at("ok")},
        {"duration_ms", duration_ms}, {"response_bytes", response_bytes}, {"error_code", code}};
}

LocalResidentFrame LocalResidentFrame::reply(Json response, bool reusable, Clock::time_point started, const Json& intervals) {
    auto encoded = response.dump();
    if (encoded.size() + 1 > response_limit) {
        response = local_rpc::failure(response.at("request_id"), "service-frame-too-large",
                                      "Resident response exceeds its byte limit.");
        encoded = response.dump();
    }
    const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
    auto metric = local_worker_metric(response, elapsed, encoded.size() + 1);
    if (!intervals.empty()) {
        auto waits = intervals;
        if (auto it = waits.find("thread_cpu_ms"); it != waits.end()) {
            auto cpu = query_thread_cpu(*it);
            if (!cpu.empty()) metric["thread_cpu_ms"] = std::move(cpu);
            waits.erase(it);
        }
        if (!waits.empty()) metric["reader_wait_ms"] = std::move(waits);
    }
    if (response.contains("result") && response.at("result").contains("phase_ms"))
        metric["phase_ms"] = response.at("result").at("phase_ms");
    // Only splice complete values serialized here. The measured bytes are
    // exactly the bytes embedded in the frame, including any JSON escapes.
    std::string frame = R"({"kind":"response","metric":)";
    frame += metric.dump();
    frame += R"(,"response":)";
    frame += encoded;
    frame += reusable ? R"(,"reusable":true})" : R"(,"reusable":false})";
    return {std::move(frame), reusable};
}

LocalResidentWorker::LocalResidentWorker(const Json& payload, const Continuation& continuation) {
    PreparationMeasurements preparation;
    request_.maintenance_progress = [&](const std::string& stage) { preparation.stage(stage); };
    if (!payload.is_object() || payload.size() != 7u + payload.contains("live_qualification") +
            payload.contains("startup") + payload.contains("retain_on_change") + payload.contains("preload") +
            payload.contains("parallel_audit") + payload.contains("parallel_cache") ||
        (payload.contains("parallel_cache") && (payload.at("parallel_cache") != true ||
            !payload.contains("startup") || payload.contains("preload") || payload.contains("live_qualification"))) ||
        (payload.contains("parallel_audit") && (payload.at("parallel_audit") != true ||
            !payload.contains("live_qualification") || payload.contains("startup") || payload.contains("preload"))) ||
        (payload.contains("retain_on_change") && payload.at("retain_on_change") != true) ||
        payload.at("schema_version") != "shin.local-resident.v1" ||
        payload.at("version") != SHIN_OBSERVER_VERSION || payload.at("core_version") != SHIN_VERSION)
        throw Error("resident-frame-invalid", "Invalid resident preparation envelope.");
    request_.command = "status";
    request_.root = local_rpc::string_field(payload, "root", 4096);
    request_.home = local_rpc::string_field(payload, "home", 4096);
    request_.maintenance_root_identity = local_rpc::string_field(payload, "root_identity", 128);
    request_.maintenance_workspace_identity = local_rpc::string_field(payload, "workspace_identity", 128);
    require_binding(request_);
    auto live = live_qualification(payload);
    live.allow_parallel_audit = payload.contains("parallel_audit");
    live.allow_cache_overlap = live.allow_parallel_audit || payload.contains("parallel_cache");
    if (payload.contains("preload")) {
        if (payload.at("preload") != true || !continuation || !live.prior.empty() || payload.contains("startup") ||
            !payload.contains("retain_on_change"))
            throw Error("resident-frame-invalid", "Invalid reader preload.");
        live.await_publication = [&continuation](const LocalLiveQualification::WarmCache& warm) {
            const auto until = Clock::now() + std::chrono::seconds(20);
            auto frame = continuation(until);
            if (frame == Json{{"kind", "warm-cache"}}) {
                warm(until);
                frame = continuation(until);
            }
            if (!frame.is_object() || frame.size() != 3 || frame.value("kind", "") != "published" ||
                !frame.contains("live_qualification"))
                throw Error("resident-frame-invalid", "Invalid publication confirmation.");
            const auto snapshot = local_rpc::string_field(frame, "snapshot", 24);
            if (snapshot.size() != 24 || !snapshot.starts_with("fnv1a64:") ||
                snapshot.find_first_not_of("0123456789abcdef", 8) != std::string::npos)
                throw Error("resident-frame-invalid", "Invalid published snapshot.");
            return std::pair{snapshot, live_qualification(frame).prior};
        };
    }
    if (payload.contains("startup")) {
        const auto& startup = payload.at("startup");
        if (!live.prior.empty() || !startup.is_object() || startup.size() != 2 ||
            !startup.value("revision", Json()).is_number_unsigned())
            throw Error("resident-frame-invalid", "Invalid startup admission.");
        live.startup_snapshot = local_rpc::string_field(startup, "snapshot", 24);
        if (live.startup_snapshot.size() != 24 || !live.startup_snapshot.starts_with("fnv1a64:"))
            throw Error("resident-frame-invalid", "Invalid startup snapshot.");
        request_.maintenance_lifecycle_revision = startup.at("revision").get<std::uint64_t>();
    }
    request_.live_qualification = &live;
    request_.query_session = &session_;
    const auto retry_until = Clock::now() + std::chrono::seconds(2);
    for (;;) {
        try {
            const auto result = local_project(request_);
            if (result.at("ok") != true || !session_)
                throw Error("resident-not-qualified", "Project generation is not qualified for resident retrieval.");
            break;
        } catch (const Error& error) {
            if (live.await_publication || (error.code != "project-busy" && error.code != "binding-changed") ||
                Clock::now() >= retry_until) throw;
            session_.reset();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    request_.query_session = nullptr;
    request_.live_qualification = nullptr;
    if (!observed_unchanged()) throw Error("project-updating", "Sources changed during preparation.");
    preparation_ = session_->description();
    allow_selection_ = payload.contains("retain_on_change") && session_->can_retain_sources();
    if (!live.startup_snapshot.empty()) {
        if (live.verified.empty() || live.reused || preparation_.at("snapshot_id") != live.startup_snapshot)
            throw Error("project-updating", "Startup requires normal background qualification.");
        startup_proof_ = std::move(live.verified);
        preparation_["startup_qualification"] = true;
    }
    preparation_["live_checks_reused"] = live.reused;
    if (live.await_publication) preparation_["publication_preloaded"] = true;
    preparation_["reader_preparation"] = preparation.finish();
    if (live.cache_overlap_ms > 0)
        preparation_["reader_preparation"]["cache_overlap_ms"] = live.cache_overlap_ms;
    if (live.source_audit_ms > 0) {
        preparation_["reader_preparation"]["source_audit_ms"] = live.source_audit_ms;
        preparation_["reader_preparation"]["parallel_audit"] = live.parallel_audit_used;
    }
    if (preparation_.value("source_cache_cloned", false))
        preparation_["reader_preparation"]["source_cache_cloned"] = true;
    if (auto bytes = preparation_.find("snapshot_cloned_bytes"); bytes != preparation_.end()) {
        preparation_["reader_preparation"]["snapshot_cloned_bytes"] = *bytes;
        preparation_.erase(bytes);
    }
    if (auto cache = preparation_.find("cache_restore_ms"); cache != preparation_.end()) {
        preparation_["reader_preparation"]["cache_restore_ms"] = std::move(*cache);
        preparation_.erase(cache);
    }
    request_.maintenance_progress = {};
}
bool LocalResidentWorker::observed_unchanged() const { return session_->observed_unchanged(); }
std::optional<Json> LocalResidentWorker::idle_notification() {
    if (!session_->idle_change_pending()) return {};
    if (!allow_selection_ || !session_->can_retain_sources())
        return Json{{"kind", "invalidated"}, {"code", "project-updating"}};
    if (notified_.exchange(true)) return {};
    session_->release_for_selection();
    return Json{{"kind", "sources-changed"}};
}
Json LocalResidentWorker::ready() const {
    Json frame{{"kind", "ready"}, {"preparation", preparation_}};
    if (!startup_proof_.empty()) frame["startup_proof"] = startup_proof_;
    return frame;
}
bool LocalResidentWorker::dispatch(const std::string& frame, Clock::time_point started,
                                   const EditCheckpoint& checkpoint,
                                   const std::function<void(const std::string&)>& send) {
    if (!frame.starts_with("[")) {
        auto result = execute(frame, started, checkpoint);
        send(result.payload);
        return result.reusable;
    }
    // A pair never crosses the public RPC boundary. Check the whole pair
    // before executing either member. No edit hints or session mutations.
    const auto pair = parse_json(frame);
    if (!allow_selection_ || !pair.is_array() || pair.size() != 3 ||
        pair[0] != preparation_.at("snapshot_id"))
        throw Error("resident-frame-invalid", "Invalid read generation.");
    for (int i : {1, 2}) {
        const auto& read = pair[i];
        local_rpc::validate_request(read);
        if (read.at("root") != request_.root.string() ||
            !(read.at("command") == "query" || (read.at("command") == "read" && read.at("snapshot") == pair[0])))
            throw Error("resident-frame-invalid", "Invalid generation read.");
    }
    if (pair[1].at("request_id") == pair[2].at("request_id"))
        throw Error("resident-frame-invalid", "Duplicate read identity.");

    // The async invocation borrows only this generation. Its future joins
    // even if output fails. No detached work survives an invalidation.
    std::mutex order;
    std::future<LocalResidentFrame> peer;
    // Release the turn before destroying the joining future on every exit.
    std::unique_lock turn(order);
    LocalReadLane owner(session_.get());
    owner.admit_peer = [&](LocalReadLane::Pin pin) {
        try {
            peer = std::async(std::launch::async, [&, pin = std::move(pin)] {
                LocalReadLane next(session_.get());
                next.pin = pin;
                next.delivery_order = &order;
                return run(pair[2].dump(), started, {}, &next);
            });
        } catch (const std::system_error&) { /* Resource pressure: serve in order. */ }
    };
    const auto first = run(pair[1].dump(), started, {}, &owner);
    turn.unlock();
    send(first.payload);
    if (!first.reusable) return false;
    const auto second = peer.valid() ? peer.get() : execute(pair[2].dump(), started);
    send(second.payload);
    return second.reusable;
}

LocalResidentFrame LocalResidentWorker::execute(const std::string& frame, Clock::time_point started,
                                                const EditCheckpoint& checkpoint) {
    return run(frame, started, checkpoint, nullptr);
}
LocalResidentFrame LocalResidentWorker::run(const std::string& frame, Clock::time_point started,
                                            const EditCheckpoint& checkpoint, LocalReadLane* lane) {
    std::string id;
    Json response, intervals = Json::object();
    bool reusable = true, selection = false, edit_read = false;
    const auto notice = [&](const char* kind) -> LocalResidentFrame {
        return {Json{{"kind", kind}, {"request_id", id}, {"reusable", true}}.dump(), true};
    };
    const auto pending = [&] {
        // The replacement snapshot cannot satisfy a retired file token.
        // Keep the original wait for queries and ordinary published reads.
        if (edit_read) return LocalResidentFrame::reply(
            local_rpc::failure(id, "source-snapshot-mismatch", "Query the project again for current source text."),
            true, started);
        return notice("selection-pending");
    };
    try {
        auto payload = parse_json(frame);
        std::string selection_inventory, selection_edits;
        bool defer_edit = false, check_waiters = false;
        // Private service-to-reader hint only. Public RPC validation rejects it.
        if (allow_selection_ && payload.is_object() && payload.value("refresh_selection", Json()) == true) {
            payload.erase("refresh_selection");
            selection = true;
            const auto take_digest = [&](const char* key, bool edits = false) {
                auto value = local_rpc::string_field(payload, key, edits ? LocalEditIndex::max_proof_bytes : 64);
                if ((!edits && value.size() != 64) || !LocalEditIndex::valid_proof(value))
                    throw Error("service-request-invalid", "Invalid private selection digest.");
                payload.erase(key);
                return value;
            };
            if (payload.contains("selection_inventory")) {
                selection_inventory = take_digest("selection_inventory");
                if (payload.contains("selection_edits")) selection_edits = take_digest("selection_edits", true);
                if (!selection_edits.empty() && payload.value("defer_edit", Json()) == true) {
                    payload.erase("defer_edit");
                    defer_edit = true;
                } else if (!selection_edits.empty() && payload.value("check_edit_waiters", Json()) == true) {
                    payload.erase("check_edit_waiters");
                    check_waiters = true;
                }
            }
        }
        local_rpc::validate_request(payload);
        id = payload.at("request_id");
        if (payload.at("root") != request_.root.string()) throw Error("service-project-denied", "Resident root differs.");
        auto request = request_;
        request.command = payload.at("command");
        request.diagnostic = payload.value("diagnostic", false);
        request.query = payload.at("query");
        request.path = payload.at("path");
        request.record = payload.at("record");
        request.snapshot = payload.at("snapshot");
        request.source_range = payload.value("range", Json());
        request.inspect_symbol = payload.value("symbol", "");
        request.inspect_cursor = payload.value("cursor", "");
        request.inspect_analysis = payload.value("analysis", Json());
        local_session_fields(payload, request);
        edit_read = request.command == "read" && LocalEditIndex::token(request.snapshot);
        using Mode = LocalQuerySession::ReadMode;
        const bool notify = allow_selection_ && (request.command == "query" || request.command == "read");
        const auto mode = selection ? (defer_edit ? Mode::published_first : Mode::selected_only)
                                    : (notify ? Mode::notify_on_edit : Mode::current);
        // The publisher may finish its stale observation before the native
        // queue reaches this reader. Yield once before spending the selection.
        // This only schedules admission. A lost event never admits an edit,
        // and independent checks still work for unchanged files on retry.
        if (selection) {
            session_->release_for_selection();
            if (std::exchange(first_selection_, false) && !selection_inventory.empty() &&
                !edit_read && !session_->idle_change_pending())
                return notice("selection-busy");
        }
        response = local_rpc::reply(id);
        // Admission and edited-file verification share one check for new
        // peers. A yield unwinds the selection and its publication lock.
        std::function<void()> edit_progress;
        if (check_waiters && checkpoint) {
            edit_progress = [&] {
                if (!check_waiters || Clock::now() - started < kExecutionWaitLimit / 3) return;
                check_waiters = false;
                const auto answer = checkpoint(Json{{"kind", "edit-checkpoint"}, {"request_id", id}},
                                               Clock::now() + std::chrono::seconds(2));
                if (answer.size() != 2 || answer.at("request_id") != id || !answer.at("yield").is_boolean())
                    throw Error("resident-frame-invalid", "Invalid edit scheduling decision.");
                if (answer.at("yield") == true)
                    throw Error("selection-deferred", "Edited file verification yielded to a waiting request.");
            };
        }
        response["result"] = session_->execute(request, mode, selection_inventory, selection_edits,
                                               edit_progress, &intervals, lane);
        if (response.at("result").is_null()) {
            if (selection) return pending();
            // An edit raced the first dispatch. No retrieval has run.
            notified_ = true;
            session_->release_for_selection();
            return notice("sources-changed");
        }
        response["ok"] = response.at("result").at("ok");
    } catch (const Error& error) {
        if (selection && error.code == "selection-deferred") return notice("selection-deferred");
        if (selection && error.code == "selection-interrupted") return notice("selection-interrupted");
        if (selection && error.code == "selection-publication-busy")
            return notice("selection-busy");
        if (selection && error.code == "project-updating") return pending();
        response = local_rpc::failure(id, error.code, error.what(), error.diagnostic);
        reusable = error.code == "source-snapshot-mismatch" || error.code == "service-method-denied" ||
            error.code == "partial-file-path-required" ||
            error.code.starts_with("session-") || error.code == "invalid-session-identity" ||
            error.code == "source-read-invalid-range" || error.code == "source-read-range-budget" ||
            error.code == "source-read-file-budget" || error.code == "inspect-page-budget";
    } catch (const shin::context::CliError& error) {
        if (selection && (error.code() == "source-read-hash-mismatch" ||
            error.code() == "unsafe-execution-file" || error.code() == "file-changed-during-verification"))
            return pending();
        response = local_rpc::failure(id, error.code(), error.what(), error.diagnostic());
        // A rejected empty/whitespace query changes no reader or publication state.
        reusable = error.code() == "missing-query" ||
            error.code() == "source-read-invalid-range" ||
            error.code().starts_with("source-read-unknown") || error.code().starts_with("invalid-inspect-") ||
            error.code() == "inspect-page-budget" ||
            error.code().starts_with("session-") || error.code().starts_with("invalid-session");
    } catch (const std::exception&) {
        response = local_rpc::failure(id, "service-request-failed", "Resident project request failed.");
        reusable = false;
    }
    return LocalResidentFrame::reply(std::move(response), reusable, started, intervals);
}
}
