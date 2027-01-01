#include "shin/observer/local_telemetry.h"
#include "shin/observer/observer.h"
#include <algorithm>
#include "shin/observer/local_project.h"
#include "shin/observer/local_refresh_stages.h"
#include "local_refresh_policy.h"
#include "local_wait_events.h"
#include "local_refresh_recovery.h"
#include <array>
#include <cmath>
#include <set>
#ifdef __APPLE__
#include <mach/mach.h>
#elif defined(__linux__)
#include <fstream>
#include <unistd.h>
#elif defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#endif

namespace shin::observer {
namespace {
std::string diagnostic_code(const Json& value) {
    if (!value.is_string()) return {};
    const auto& text = value.get_ref<const std::string&>();
    if (text.size() > 96 || !std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    })) return "unclassified";
    return text;
}

constexpr const char* input_timings[]{"input_select_ms", "input_extract_ms", "input_assemble_ms",
    "input_fence_ms", "input_render_ms", "input_admit_ms", "input_user_ms", "input_system_ms"};

// Keep the incident visible even when timings and stage RSS together exceed
// the history row budget. Only compact diagnostics, never verification input.
void bound_refresh_work(Json& work, const std::string& last_stage) {
    if (work.dump().size() <= kRefreshWorkLimitBytes) return;
    work["truncated"] = true;
    for (auto& [key, value] : work.items()) {
        if (key.ends_with("_ms") && value.is_number_float())
            value = std::round(value.get<double>() * 1000.0) / 1000.0;
    }
    if (work.dump().size() <= kRefreshWorkLimitBytes) return;
    if (auto peaks = work.find("worker_rss_peak_bytes"); peaks != work.end() && !peaks->empty()) {
        const auto peak = std::max_element(peaks->begin(), peaks->end());
        Json retained{{peak.key(), *peak}};
        if (peaks->contains(last_stage)) retained[last_stage] = peaks->at(last_stage);
        *peaks = std::move(retained);
    }
    if (work.dump().size() <= kRefreshWorkLimitBytes) return;
    // Even maximum-width counters must leave room for the trigger and cause.
    Json brief{{"truncated", true}};
    for (const auto* key : {"worker_rss_peak_bytes", "trigger", "interactive", "temporary_worker",
            "queue_ms", "watch_write_ms", "cpu_busy_pct", "parallelism_limit", "idle_checkpoint_hit", "idle_checkpoint_miss",
            "idle_observation_failure", "idle_checkpoint_dropped", "source_files",
            "validation_verified_source_files", "validation_metadata_only_files", "validation_full_passes",
            "validation_drain_timeouts", "validation_drain_pending", "validation_peer_checks",
            "validation_peer_busy", "validation_peer_changed", "source_peer_busy", "source_peer_changed",
            "validation_source_events", "validation_watch_unavailable", "validation_watch_reused",
            "source_peer_checks", "source_membership_walks",
            "source_transfer_walks"})
        if (work.contains(key)) brief[key] = work.at(key);
    for (const auto* key : input_timings)
        if (work.contains(key)) brief[key] = work.at(key);
    // A single additional counter can push the normal record over its cap.
    // Fill the remaining space in priority order instead of dropping all
    // evidence of independent validation and incremental work at once.
    auto size = brief.dump().size();
    const auto keep = [&](const std::string& key, const Json& value) {
        // All keys here are known ASCII field names. Include the comma,
        // quotes and colon, with the exact serialized size of the value.
        const auto bytes = key.size() + 4 + value.dump().size();
        if (size + bytes > kRefreshWorkLimitBytes) return;
        brief[key] = value;
        size += bytes;
    };
    for (const auto* key : {"preload_decision", "preload_cpu_pct", "validation_generation_runs", "validation_reuses", "validation_verified_source_bytes",
            "source_cache_builds", "source_reused_files", "source_reused_extractions", "candidate_saved_reads",
            "candidate_drain_retried",
            "reused_binding_segments",
            "retained_source_descriptors", "retained_source_segments", "validation_freshness_ms",
            "source_persist_ms", "source_cache_update_bytes", "source_cache_retained_bytes",
            "source_transfer_ms", "source_transfer_joint_bytes",
            "source_transfer_verify_ms", "source_transfer_inputs_ms", "source_transfer_snapshot_ms",
            "source_transfer_before_ms", "source_transfer_after_ms", "source_transfer_load_ms", "source_transfer_bind_ms",
            "source_transfer_source_read_ms", "source_transfer_artifact_read_ms", "source_transfer_mixed_read_ms",
            "copied_term_records", "retained_term_records", "retained_term_bytes",
            "reused_fact_rows", "reused_fact_bytes", "candidate_reused_bytes",
            "transfer_observation_reused", "live_checks_reused", "remapped_fact_postings"}) {
        if (const auto it = work.find(key); it != work.end()) keep(it.key(), *it);
    }
    // One extra counter should only displace fields that no longer fit.
    // work was already filtered. Never draw values from the original report.
    for (const auto& [key, value] : work.items())
        if (!brief.contains(key)) keep(key, value);
    work = std::move(brief);
}

Json resident_bytes() {
#ifdef __APPLE__
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (::task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS)
        return static_cast<std::uint64_t>(info.resident_size);
#elif defined(__linux__)
    std::ifstream stat("/proc/self/statm");
    std::uint64_t virtual_pages = 0, pages = 0;
    const auto page = ::sysconf(_SC_PAGESIZE);
    if (page > 0 && stat >> virtual_pages >> pages) return pages * static_cast<std::uint64_t>(page);
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS usage{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &usage, static_cast<DWORD>(sizeof(usage))))
        return static_cast<std::uint64_t>(usage.WorkingSetSize);
#endif
    return nullptr;
}
} // namespace

void bound_local_service_status(Json& status) {
    auto& telemetry = status.at("telemetry");
    if (!telemetry.contains("projection"))
        telemetry["projection"] = {{"byte_limit", kLocalStatusByteLimit}, {"truncated", false},
                                   {"omitted_rows", Json::object()}};
    auto& projection = telemetry.at("projection");
    auto bytes = status.dump().size();
    // Trim copies, never the live rings or SQLite. Preserve current health,
    // counters, a recent MCP session and useful live charts before bulky history.
    // The final entries release those reserves only if essential state needs it.
    struct Detail { const char* path; bool newest_first; const char* flag; std::size_t keep = 0; };
    for (const auto& detail : {
            Detail{"/mcp_activity/session_rows", true, "/mcp_activity/sessions_truncated", 1},
            Detail{"/request_metrics/recent", false, "/request_metrics/recent_truncated", 16},
            Detail{"/refresh_diagnostics", false, "/refresh_diagnostics_truncated"},
            Detail{"/events", false, nullptr}, Detail{"/samples", false, nullptr, 61},
            Detail{"/history/events", true, nullptr},
            Detail{"/history/model_cohorts", true, "/history/model_cohorts_truncated"},
            Detail{"/history/refresh_diagnostics", true, "/history/refresh_diagnostics_truncated"},
            Detail{"/history/refresh_aggregates", false, "/history/refresh_aggregates_truncated"},
            Detail{"/history/admission_cohorts", true, "/history/admission_cohorts_truncated"},
            Detail{"/history/request_cohorts", true, "/history/request_cohorts_truncated"},
            Detail{"/history/project_searches", true, "/history/project_searches_truncated"},
            Detail{"/history/timeline", false, nullptr},
            Detail{"/history/minute_timeline", false, nullptr},
            Detail{"/mcp_activity/session_rows", true, "/mcp_activity/sessions_truncated"},
            Detail{"/request_metrics/recent", false, "/request_metrics/recent_truncated"},
            Detail{"/samples", false, nullptr}}) {
        const Json::json_pointer path(detail.path);
        if (!telemetry.contains(path)) continue;
        auto& rows = telemetry.at(path);
        while (bytes > kLocalStatusByteLimit && rows.size() > detail.keep) {
            // Reserve metadata growth once per batch, not a full JSON dump per row.
            const auto excess = bytes - kLocalStatusByteLimit + 256;
            std::size_t freed = 0, removed = 0;
            while (rows.size() > detail.keep && freed < excess) {
                const auto index = detail.newest_first ? rows.size() - 1 : 0;
                freed += rows.at(index).dump().size() + (rows.size() > 1 ? 1 : 0);
                rows.erase(index);
                ++removed;
            }
            auto& omissions = projection.at("omitted_rows");
            omissions[detail.path] = omissions.value(detail.path, std::size_t{0}) + removed;
            projection["truncated"] = true;
            if (detail.flag) telemetry[Json::json_pointer(detail.flag)] = true;
            bytes = status.dump().size();
        }
    }
    if (bytes > kLocalStatusByteLimit)
        throw Error("service-status-too-large", "Essential local service status exceeds its byte budget.");
}

void LocalTelemetry::open_history(const fs::path& directory, const fs::path& mcp_directory) {
    history = std::make_unique<LocalHistory>(directory);
    mcp_activity = std::make_unique<LocalMcpActivity>(mcp_directory.empty() ? directory.parent_path() / "mcp-history" : mcp_directory,
                                                      LocalMcpActivity::Mode::sessions);
}
void LocalTelemetry::close_history() { history.reset(); mcp_activity.reset(); }

void LocalTelemetry::detach(const fs::path& root) {
    if (projects.erase(root.string()) == 0) return;
    events.push_back({{"project_id", digest(root.string())}, {"name", root.filename().string()},
        {"phase", "detached"}, {"at_ms", now_ms()},
        {"elapsed_ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()},
        {"error_code", ""}, {"recoveries", 0}, {"last_recovery", ""}});
    if (events.size() > 32) events.pop_front();
    if (history) history->append("event", events.back());
}

void LocalTelemetry::record(const fs::path& root, const Json& state) {
    static const std::set<std::string> retry_reasons_allowed{"refresh-suspended", "refresh-superseded",
        "file-changed-during-verification", "writer-busy", "project-busy"};
    const auto last = state.value("last_result", Json::object());
    const auto retry = state.value("retry_reason", last.is_object() ? last.value("retry_reason", "") : std::string{});
    const auto key = root.string();
    if (!projects.contains(key) && projects.size() >= 16) return;
    auto& project = projects[key];
    const auto phase = state.at("phase").get<std::string>();
    const auto ticks = state.at("ticks").get<std::uint64_t>();
    if (phase == "checking" && (project.value.is_null() || project.value.value("phase", "") != "checking"))
        project.activity = Clock::now();
    if (phase != "checking" && (project.value.is_null() || project.value.value("ticks", std::uint64_t{0}) != ticks))
        project.completed = Clock::now();
    if (phase != "checking") {
        project.completed_phase = phase;
        project.activity = {};
        if (phase == "current") project.succeeded = Clock::now();
    }
    Json value{{"id", digest(key)}, {"name", root.filename().string()}, {"root", key}, {"phase", phase},
        {"ticks", ticks}, {"publications", state.at("publications")},
        {"preparations", state.value("preparations", std::uint64_t{0})}, {"failures", state.at("failures")},
        {"superseded_refreshes", state.value("superseded_refreshes", std::uint64_t{0})},
        {"suspended_refreshes", state.value("suspended_refreshes", std::uint64_t{0})},
        {"retry_reason", retry_reasons_allowed.contains(retry) ? retry : ""},
        {"recoveries", state.value("recoveries", std::uint64_t{0})},
        {"last_recovery", state.value("last_recovery", "")},
        {"retry_after_ms", state.value("retry_after_ms", 1000)},
        {"idle_checks", state.value("idle_checks", 0)},
        {"change_monitor_healthy", state.value("change_monitor_healthy", false)},
        {"change_monitor_restarts", state.value("change_monitor_restarts", std::uint64_t{0})},
        {"change_monitor_recoveries", state.value("change_monitor_recoveries", std::uint64_t{0})},
        {"last_change_monitor_error", diagnostic_code(state.value("last_change_monitor_error", Json()))},
        {"authority", state.at("refresh_authority")}, {"last_tick_ms", state.value("last_tick_duration_ms", 0.0)},
        {"error_code", ""}, {"next_action", ""}};
    const auto result = state.value("last_result", Json(nullptr));
    value["quality_warning"] = nullptr;
    const auto quality = result.is_object() && result.contains("quality_warning") ? result.at("quality_warning") :
        project.value.is_object() ? project.value.value("quality_warning", Json()) : Json();
    if (quality.is_object() && quality.value("state", Json()) == "degraded") {
        const auto diagnostic = bounded_failure_diagnostic(quality.value("diagnostic", Json()));
        if (!diagnostic.is_null()) value["quality_warning"] = {{"state", "degraded"}, {"diagnostic", diagnostic}};
    }
    value["documentation_warnings"] = project.value.is_object() ?
        project.value.value("documentation_warnings", Json(0)) : Json(0);
    if (result.is_object()) {
        const auto warnings = result.value("documentation_warnings", Json());
        if (warnings.is_number_integer() && warnings >= 0)
            value["documentation_warnings"] = std::min<std::uint64_t>(warnings.get<std::uint64_t>(), 1000000);
        if (const auto coverage = result.find("source_coverage"); coverage != result.end() &&
            coverage->is_object() && coverage->value("reason", "") == "profile-revision-pending")
            value["source_coverage"] = {{"state", "partial"}, {"reason", "profile-revision-pending"}};
        if (result.contains("candidate_diagnostic")) {
            const auto diagnostic = bounded_failure_diagnostic(result.at("candidate_diagnostic"));
            if (!diagnostic.is_null()) value["validation_diagnostic"] = diagnostic;
        }
        if (result.contains("error") && result.at("error").is_object()) {
            value["error_code"] = diagnostic_code(result.at("error").value("code", Json("refresh-failed")));
            const auto diagnostic = bounded_failure_diagnostic(result.at("error").value("diagnostic", Json()));
            if (!diagnostic.is_null()) value["validation_diagnostic"] = diagnostic;
        }
        if (value.at("error_code") == "" && result.value("ok", true) == false &&
            result.value("phase", "") != "coalescing") {
            const auto observation = result.value("observation", Json(nullptr));
            if (observation.is_object()) value["error_code"] = diagnostic_code(observation.value("reason_code", Json(nullptr)));
            if (value.at("error_code") == "" && result.contains("diagnostic_ids") &&
                result.at("diagnostic_ids").is_array() && !result.at("diagnostic_ids").empty())
                value["error_code"] = "project-check-failed";
        }
        value["next_action"] = result.value("next_action", "");
        if (phase == "blocked" && value.at("next_action") == "")
            if (const auto* advice = refresh_recovery(value.at("error_code").get_ref<const std::string&>()))
                value["next_action"] = advice->action;
    }
    const bool active_issue = phase == "blocked" || (phase == "checking" && project.completed_phase == "blocked");
    const bool retrying = active_issue && (retryable_preparation(value.at("error_code").get_ref<const std::string&>()) ||
        (value.at("error_code") == "refresh-not-current" && value.at("retry_after_ms") > 0));
    if (retrying) value["next_action"] = "wait-for-background-refresh";
    value["recovering"] = retrying || (!active_issue && (phase == "checking" || phase == "coalescing") &&
        result.is_object() && result.value("recovery_pending", false));
    if (active_issue && !value.at("error_code").get<std::string>().empty())
        project.last_error = value.at("error_code").get<std::string>();
    value["active_issue"] = active_issue;
    value["last_completed_phase"] = project.completed_phase;
    value["last_error_code"] = project.last_error;
    if (phase != "checking") {
        const auto event_key = phase + ":" + value.at("publications").dump() + ":" +
            value.at("preparations").dump() + ":" + value.at("recoveries").dump() + ":" +
            value.at("suspended_refreshes").dump() + ":" + value.at("retry_reason").dump() + ":" +
            value.at("change_monitor_restarts").dump() + ":" + value.at("change_monitor_recoveries").dump() + ":" +
            value.at("error_code").get<std::string>();
        if (event_key != project.event_key) {
            events.push_back({{"project_id", value.at("id")}, {"name", value.at("name")}, {"phase", phase},
                {"at_ms", now_ms()}, {"elapsed_ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()},
                {"error_code", value.at("error_code")}, {"recoveries", value.at("recoveries")},
                {"last_recovery", value.at("last_recovery")}});
            if (events.size() > 32) events.pop_front();
            if (history) history->append("event", events.back());
            project.event_key = event_key;
        }
    }
    project.value = std::move(value);
}

void LocalTelemetry::sample(std::size_t workers,
                            const std::function<std::optional<std::uint64_t>()>& read_child_rss) {
    const auto now = Clock::now();
    if (last_sample != Clock::time_point{} && now - last_sample < std::chrono::seconds(1)) return;
    const auto child_rss = read_child_rss ? read_child_rss() : std::optional<std::uint64_t>{0};
    last_sample = now;
    const auto own = resident_bytes();
    const Json rss = own.is_number_unsigned() && child_rss ? Json(own.get<std::uint64_t>() + *child_rss) : Json(nullptr);
    samples.push_back({{"elapsed_ms", std::chrono::duration_cast<std::chrono::milliseconds>(now - started).count()},
        {"rss_bytes", rss}, {"workers", workers}, {"requests_started", requests}});
    if (samples.size() > 120) samples.pop_front();
    if (history && (last_persisted_sample == Clock::time_point{} || now - last_persisted_sample >= std::chrono::seconds(30))) {
        history->append("sample", samples.back());
        last_persisted_sample = now;
    }
}

void LocalTelemetry::Activity::add(std::size_t method, const Json& report, std::size_t session_limit) {
    ++calls.at(method);
    if (report.is_object() && report.value("purpose", Json()) == "diagnostic") ++diagnostic;
    const auto session = report.is_object() ? report.value("session_id", Json()) : Json();
    const auto model = report.is_object() ? report.value("model_id", Json()) : Json();
    const bool valid_session = session.is_string() && session.get_ref<const std::string&>().size() == 64 &&
        session.get_ref<const std::string&>().find_first_not_of("0123456789abcdef") == std::string::npos;
    if (valid_session && model.is_string() && valid_reported_model(model.get<std::string>())) {
        const auto name = model.get<std::string>();
        if (models.contains(name) || models.size() < 16) ++models[name];
        else ++model_overflow;
    } else ++model_unknown;
    if (!session.is_string() || session.get_ref<const std::string&>().size() != 64 ||
        session.get_ref<const std::string&>().find_first_not_of("0123456789abcdef") != std::string::npos) {
        ++uncorrelated; return;
    }
    const auto& id = session.get_ref<const std::string&>();
    if (sessions.contains(id)) return;
    if (sessions.size() >= session_limit) sessions_truncated = true;
    else sessions.insert(id);
}

Json LocalTelemetry::Activity::snapshot() const {
    return {{"schema_version","shin.service-activity.v1"},{"scope","current-service-run"},
        {"calls",{{"query",calls[0]},{"inspect",calls[1]},{"read",calls[2]},{"status",calls[3]}}},
        {"diagnostic",diagnostic},{"uncorrelated",uncorrelated},
        {"reported_sessions",sessions.size()},{"sessions_truncated",sessions_truncated},
        {"catalog_calls_recorded",false},{"model_attribution","caller-reported-not-verified"},
        {"models",models},{"model_unknown",model_unknown},{"model_overflow",model_overflow}};
}

void LocalTelemetry::request_result(const fs::path& root, const std::string& method, const Json& report) {
    constexpr std::array methods{"query", "inspect", "read", "status"};
    const auto found = std::find(methods.begin(), methods.end(), method);
    if (found != methods.end()) {
        const auto index = static_cast<std::size_t>(found-methods.begin());
        activity.add(index, report, 256);
        if (const auto project = projects.find(root.string()); project != projects.end())
            project->second.service_activity.add(index, report, 64);
    }
    const bool admission_stage = report.is_object() && report.value("stage", Json()) == "admission";
    const bool pending = admission_stage && method == "status" && report.value("readiness_pending", Json()) == true;
    const bool rejected = admission_stage && !pending;
    if (!admission_stage && method != "query" && method != "inspect" && method != "read") return;
    const bool measured = report.is_object() && report.value("schema_version", "") == "shin.worker-metric.v1" &&
        report.contains("ok") && report.at("ok").is_boolean() &&
        report.contains("duration_ms") && report.at("duration_ms").is_number() &&
        std::isfinite(report.at("duration_ms").get<double>()) && report.at("duration_ms").get<double>() >= 0 &&
        report.at("duration_ms").get<double>() <= 32000 &&
        report.contains("response_bytes") && report.at("response_bytes").is_number_unsigned() &&
        report.at("response_bytes").get<std::uint64_t>() <= 128 * 1024;
    const auto metadata = report.is_object() ? report : Json::object();
    std::string code = diagnostic_code(metadata.value("error_code", Json()));
    if (code.size() > 96 || !std::all_of(code.begin(), code.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    })) code = "unclassified";
    const bool ok = measured && report.at("ok").get<bool>();
    if (pending) { ++readiness_pending; code.clear(); }
    else if (rejected) ++admission_rejections;
    else if (!measured) ++unobserved;
    else if (ok) ++responses_ready;
    else ++response_errors;
    const auto project_id = root.empty() ? "" : digest(root.string());
    const auto opaque = [&](const char* key) -> std::string {
        const auto value = metadata.value(key, Json());
        if (!value.is_string()) return "";
        const auto text = value.get<std::string>();
        return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }) ? text : "";
    };
    const auto session = opaque("session_id"), parent = opaque("parent_request_id"), generation = opaque("generation_id");
    const bool followed = !rejected && ok && (method == "read" || method == "inspect") && !parent.empty() && !session.empty() && !generation.empty() &&
        std::any_of(request_results.begin(), request_results.end(), [&](const auto& row) {
            return row.at("request_id") == parent && row.at("session_id") == session &&
                row.at("project_id") == project_id && row.at("generation_id") == generation && row.at("method") == "query" && row.at("outcome") == "response-ready";
        });
    request_results.push_back({{"project_id", project_id}, {"method", method},
        {"elapsed_ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()},
        {"outcome", pending ? "readiness-pending" : rejected ? "admission-rejected" : !measured ? "unobserved" : ok ? "response-ready" : "response-error"},
        {"duration_ms", measured ? report.at("duration_ms") : Json(nullptr)},
        {"response_bytes", measured ? report.at("response_bytes") : Json(nullptr)}, {"error_code", code}});
    auto& row = request_results.back();
    row["stage"] = admission_stage ? "admission" : "execution";
    row["request_id"] = opaque("request_id");
    row["session_id"] = session;
    const auto model = metadata.value("model_id", Json());
    if (!session.empty() && model.is_string() && valid_reported_model(model.get<std::string>())) row["model_id"] = model;
    row["generation_id"] = generation;
    row["parent_request_id"] = parent;
    row["follow_up"] = parent.empty() ? "not-reported" : followed ? "observed" : "unverified";
    const auto bounded_ms = [](const Json& value) -> Json {
        if (!value.is_number()) return nullptr;
        const auto number = value.get<double>();
        return std::isfinite(number) && number >= 0 && number <= 60000 ? value : Json(nullptr);
    };
    row["service_duration_ms"] = bounded_ms(metadata.value("service_duration_ms", Json()));
    row["wait_ms"] = bounded_ms(metadata.value("wait_ms", Json()));
    if (method == "query" && measured && metadata.contains("thread_cpu_ms")) {
        auto cpu = query_thread_cpu(metadata.at("thread_cpu_ms"));
        if (!cpu.empty()) row["thread_cpu_ms"] = std::move(cpu);
    }
    if (auto waits = wait_events(metadata.value("wait_events_ms", Json())); !waits.empty())
        row["wait_events_ms"] = std::move(waits);
    const auto retries = metadata.value("admission_retries", Json());
    row["admission_retries"] = retries.is_number_unsigned() && retries.get<std::uint64_t>() <= 1000 ? retries : Json(0);
    if (followed) ++observed_follow_ups;
    if (row["wait_ms"].is_number() && row["wait_ms"].get<double>() > 0) {
        ++admission_waits;
        if (ok && !rejected) ++wait_recoveries;
    }
    const auto reader = metadata.value("reader_state", Json());
    row["reader_state"] = reader == "cold" || reader == "warm" ? reader : Json("unknown");
    row["purpose"] = metadata.value("purpose", Json()) == "diagnostic" ? "diagnostic" : "unclassified";
    row["phase_ms"] = Json::object();
    const auto phases = metadata.value("phase_ms", Json());
    for (const auto* phase : {"admission", "documents", "source", "source_collection", "final_verification"})
        row["phase_ms"][phase] = measured && phases.is_object() ? bounded_ms(phases.value(phase, Json())) : Json(nullptr);
    if (request_results.size() > 64) request_results.pop_front();
    if (history) history->append(admission_stage ? "admission" : "request", request_results.back());
}

void LocalTelemetry::refresh_result(const fs::path& root, const Json& report) {
    static const std::set<std::string> phases_allowed{"current", "partial", "coalescing", "blocked", "paused", "unknown"};
    constexpr double max_refresh_ms = 7.0 * 24.0 * 60.0 * 60.0 * 1000.0;
    const auto outcome = report.value("outcome", "error");
    if (outcome != "success" && outcome != "error" && outcome != "paused") return;
    const auto project = root.empty() ? std::string{} : digest(root.string());
    Json phases = Json::object();
    if (report.contains("phases") && report.at("phases").is_object()) {
        for (const auto& [stage, duration] : report.at("phases").items()) {
            if (local_refresh_stage(stage) && duration.is_number() && std::isfinite(duration.get<double>()) &&
                duration.get<double>() >= 0.0 && duration.get<double>() <= max_refresh_ms)
                phases[stage] = duration.get<double>();
        }
    }
    auto duration = report.value("duration_ms", Json());
    if (!duration.is_number() || !std::isfinite(duration.get<double>()) ||
        duration.get<double>() < 0.0 || duration.get<double>() > max_refresh_ms) duration = nullptr;
    const auto optional_duration = [&](const char* key) -> Json {
        const auto value = report.value(key, Json());
        if (!value.is_number()) return nullptr;
        const auto number = value.get<double>();
        return std::isfinite(number) && number >= 0.0 && number <= max_refresh_ms ? value : Json(nullptr);
    };
    static constexpr const char* work_fields[]{"retained_source_segments", "reused_binding_segments", "retained_source_descriptors", "reused_fact_segments", "reused_fact_rows",
        "reused_fact_bytes", "copied_term_records",
        "remapped_fact_postings", "candidate_reused_files", "candidate_reused_bytes", "candidate_saved_reads",
        "publication_cloned_files", "validation_metadata_only_files", "source_files", "source_bytes", "source_chunks",
        "source_cache_builds", "source_reused_files", "source_reused_chunks", "source_reused_extractions", "source_reused_documents",
        "source_read_scan_ms", "source_chunking_ms", "source_index_ms", "source_persist_ms",
        "source_freshness_ms", "source_terminology_ms", "source_routing_ms",
        "source_membership_ms", "source_inputs_ms", "source_outputs_ms",
        "qualification_reused_output_bytes", "qualification_reused_output_files",
        "qualification_snapshot_ms", "qualification_generation_ms", "qualification_profile_ms",
        "qualification_doctor_ms", "qualification_adoption_ms",
        "qualification_freshness_ms",
        "qualification_fingerprint_ms", "qualification_ready_ms",
        "validation_profile-check_ms", "validation_check_ms", "validation_doctor_ms", "validation_vacuum_ms",
        "validation_eval_ms", "validation_pack-eval_ms", "validation_adoption-check_ms",
        "source_transfer_ms", "source_transfer_verify_ms", "source_transfer_snapshot_ms",
        "source_transfer_inputs_ms", "source_transfer_before_ms", "source_transfer_after_ms",
        "source_transfer_load_ms", "source_transfer_bind_ms",
        "source_transfer_source_read_ms", "source_transfer_artifact_read_ms", "source_transfer_mixed_read_ms",
        "validation_generation_runs", "validation_reuses", "validation_verified_source_files", "validation_verified_source_bytes",
        "metadata_reconciliation_ms", "metadata_open_ms", "metadata_verify_ms", "metadata_close_ms",
        "metadata_selection_ms", "metadata_stamps_ms", "metadata_links_ms", "metadata_outputs_ms",
        "metadata_user_ms", "metadata_system_ms",
        "worker_elapsed_ms", "queue_ms", "watch_write_ms"};
    Json work = Json::object();
    const auto supplied_work = report.value("work", Json());
    if (supplied_work.is_object()) {
        const auto number_field = [&](const char* key) {
            const auto value = supplied_work.value(key, Json());
            if (!value.is_number()) return;
            const auto number = value.get<double>();
            if (std::isfinite(number) && number >= 0.0 && number <= 1.0e15) work[key] = value;
        };
        for (const auto* key : work_fields) number_field(key);
        for (const auto* key : {"retained_term_records", "retained_term_bytes", "source_transfer_joint_bytes",
                                "source_cache_update_bytes", "source_cache_retained_bytes", "metadata_files",
                                "metadata_classification_reads", "metadata_classification_bytes"}) {
            const auto value = supplied_work.find(key);
            if (value != supplied_work.end() && value->is_number_integer()) number_field(key);
        }
        for (const auto* key : input_timings) number_field(key);
        for (const auto* key : {"metadata_open_detail", "metadata_close_detail"}) {
            const auto detail = supplied_work.find(key);
            if (detail == supplied_work.end() || !detail->is_object()) continue;
            const auto state = diagnostic_code(detail->value("state", Json()));
            if (state != "completed" && state != "timed-out" && state != "pending" && state != "unavailable")
                continue;
            Json kept{{"state", state}};
            if (state == "completed") {
                for (const auto* field : {"serialization_ms", "native_ms", "callbacks_ms"}) {
                    const auto value = detail->find(field);
                    if (value == detail->end() || !value->is_number()) continue;
                    const auto ms = value->get<double>();
                    if (std::isfinite(ms) && ms >= 0 && ms <= max_refresh_ms)
                        kept[field] = std::round(ms * 1000.0) / 1000.0;
                }
            } else if (state == "timed-out") {
                const auto stage = diagnostic_code(detail->value("waiting_on", Json()));
                for (const auto* allowed : {"dispatch", "serialization", "native", "callbacks", "completion"})
                    if (stage == allowed) kept["waiting_on"] = stage;
            }
            work[key] = std::move(kept);
        }
        if (const auto times = supplied_work.find("validation_freshness_ms");
            times != supplied_work.end() && times->is_object()) {
            Json kept = Json::object();
            for (const auto* key : {"checkpoint", "comparison", "release", "before", "bytes", "after"}) {
                const auto value = times->find(key);
                if (value == times->end() || !value->is_number()) continue;
                const auto ms = value->get<double>();
                if (std::isfinite(ms) && ms >= 0 && ms <= max_refresh_ms)
                    kept[key] = std::round(ms * 1000.0) / 1000.0;
            }
            if (!kept.empty()) work["validation_freshness_ms"] = std::move(kept);
        }
        const auto hit = supplied_work.value("idle_checkpoint_hit", Json());
        if (hit.is_boolean()) work["idle_checkpoint_hit"] = hit;
        const auto cpu = supplied_work.value("cpu_busy_pct", Json());
        if (cpu.is_number() && cpu >= 0 && cpu <= 100) work["cpu_busy_pct"] = cpu;
        const auto preload_cpu = supplied_work.value("preload_cpu_pct", Json());
        if (preload_cpu.is_number() && preload_cpu >= 0 && preload_cpu <= 100) work["preload_cpu_pct"] = preload_cpu;
        const auto decision = supplied_work.value("preload_decision", Json());
        for (const auto* value : {"waiting", "recent-read", "pressure-cleared", "qualification-retry",
                                  "no-demand", "busy", "memory-pressure", "capacity",
                                  "storage-latency", "cpu-load", "unknown-load", "not-started"})
            if (decision == value) work["preload_decision"] = value;
        const auto limit = supplied_work.value("parallelism_limit", Json());
        if (limit.is_number_unsigned() && limit == RefreshPressure::constrained_workers)
            work["parallelism_limit"] = limit;
        for (const auto* key : {"validation_full_passes", "validation_drain_timeouts", "validation_drain_pending",
                                "validation_peer_checks", "validation_source_events", "validation_watch_unavailable",
                                "validation_peer_busy", "validation_peer_changed", "source_peer_busy", "source_peer_changed",
                                "source_peer_checks", "source_membership_walks", "source_transfer_walks"}) {
            const auto count = supplied_work.find(key);
            if (count != supplied_work.end() && count->is_number_unsigned() && *count <= 65535u)
                work[key] = *count;
        }
        const auto trigger = diagnostic_code(supplied_work.value("trigger", Json()));
        if (trigger == "enrollment" || trigger == "initial" || trigger == "change" ||
            trigger == "publication" || trigger == "retry" || trigger == "periodic") work["trigger"] = trigger;
        for (const auto* key : {"live_checks_reused", "transfer_observation_reused", "validation_watch_reused", "candidate_drain_retried",
                                "interactive", "temporary_worker"}) {
            const auto reused = supplied_work.value(key, Json());
            if (reused.is_boolean()) work[key] = reused;
        }
        static const std::set<std::string> miss_reasons{"not-eligible", "no-checkpoint", "binding-changed",
            "observation-unavailable", "observation-deferred", "descriptor-budget", "filesystem-event",
            "reconciliation-failed", "response-budget"};
        const auto miss = diagnostic_code(supplied_work.value("idle_checkpoint_miss", Json()));
        if (miss_reasons.contains(miss)) work["idle_checkpoint_miss"] = miss;
        static const std::set<std::string> observation_failures{"native-monitor-failed", "native-setup-failed",
            "event-token-overflow", "event-notification-failed", "event-callback-failed", "event-batch-overflow",
            "event-byte-budget", "events-lost", "root-changed", "volume-changed", "native-start-deferred"};
        const auto observation = diagnostic_code(supplied_work.value("idle_observation_failure", Json()));
        if (miss == "observation-unavailable" && observation_failures.contains(observation))
            work["idle_observation_failure"] = observation;
        const auto dropped = diagnostic_code(supplied_work.value("idle_checkpoint_dropped", Json()));
        if (dropped == "descriptor-budget" || dropped == "metadata-budget") work["idle_checkpoint_dropped"] = dropped;
        const auto rss = supplied_work.value("worker_rss_peak_bytes", Json());
        if (rss.is_object()) {
            Json peaks = Json::object();
            for (const auto& [stage, bytes] : rss.items()) {
                if (local_refresh_stage(stage) && bytes.is_number_unsigned() && bytes.get<std::uint64_t>() <= 1'000'000'000'000'000ULL)
                    peaks[stage] = bytes;
            }
            if (!peaks.empty()) work["worker_rss_peak_bytes"] = std::move(peaks);
        }
        bound_refresh_work(work, report.value("last_stage", ""));
    }
    const auto phase = report.value("phase", "unknown");
    Json row{{"project_id", project}, {"outcome", outcome}, {"phase", phases_allowed.contains(phase) ? phase : "unknown"},
        {"duration_ms", duration},
        {"active_ms", optional_duration("active_ms")}, {"sleep_ms", optional_duration("sleep_ms")},
        {"work", std::move(work)},
        {"error_code", diagnostic_code(report.value("error_code", ""))},
        {"last_stage", local_refresh_stage(report.value("last_stage", "")) ? report.value("last_stage", "") : ""},
        {"phases", std::move(phases)}};
    if (verification_timeout(row.at("error_code").get_ref<const std::string&>())) {
        if (const auto it = projects.find(root.string()); it != projects.end())
            it->second.last_timeout_stage = row.at("last_stage").get<std::string>();
    }
    if (refresh_results.size() == 32) refresh_results.pop_front();
    refresh_results.push_back(row);
    if (history) history->append("refresh", row);
}

Json LocalTelemetry::retained_chart_history(bool include_project_searches) const {
    return history ? history->chart_snapshot(include_project_searches) : Json{{"status", "disabled"}};
}

Json LocalTelemetry::snapshot() const {
    const auto now = Clock::now();
    auto rows = Json::array();
    for (const auto& [key, project] : projects) {
        (void)key;
        auto value = project.value;
        if (!project.last_timeout_stage.empty()) value["last_timeout_stage"] = project.last_timeout_stage;
        value["activity"] = project.service_activity.snapshot();
        value["last_check_age_ms"] = project.completed == Clock::time_point{} ? Json(nullptr) :
            Json(std::chrono::duration_cast<std::chrono::milliseconds>(now - project.completed).count());
        value["last_success_age_ms"] = project.succeeded == Clock::time_point{} ? Json(nullptr) :
            Json(std::chrono::duration_cast<std::chrono::milliseconds>(now - project.succeeded).count());
        value["activity_age_ms"] = project.activity == Clock::time_point{} ? Json(nullptr) :
            Json(std::chrono::duration_cast<std::chrono::milliseconds>(now - project.activity).count());
        rows.push_back(std::move(value));
    }
    std::vector<double> durations;
    for (const auto& row : request_results)
        if (row.at("method") == "query" && row.at("outcome") == "response-ready" && row.at("duration_ms").is_number())
            durations.push_back(row.at("duration_ms"));
    std::sort(durations.begin(), durations.end());
    const auto percentile = [&](double fraction) -> Json {
        if (durations.empty()) return nullptr;
        return durations[static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(durations.size()))) - 1];
    };
    return {{"schema_version", "shin.local-service-telemetry.v1"}, {"captured_at_ms", now_ms()},
        {"uptime_ms", std::chrono::duration_cast<std::chrono::milliseconds>(now - started).count()},
        {"scope", "service-and-owned-workers-current-run"}, {"durable", false}, {"requests_started", requests},
        {"project_states", std::move(rows)}, {"samples", samples}, {"events", events},
        {"history", history ? history->snapshot() : Json{{"status", "disabled"}}},
        {"refresh_diagnostics", refresh_results}, {"activity", activity.snapshot()},
        {"mcp_activity", mcp_activity ? mcp_activity->snapshot() : Json{{"status", "disabled"}}},
        {"request_metrics", {{"scope", "worker-execution-until-response-ready"},
            {"service_duration_scope", "complete-request-received-until-response-ready"},
            {"purpose_policy", "explicit-diagnostic-otherwise-unclassified"},
            {"correlation_policy", "optional-opaque-client-session-explicit-parent"},
            {"follow_up_scope", "successful-read-or-inspect-of-recent-same-project-session-generation-query;not-task-success"},
            {"responses_ready", responses_ready}, {"response_errors", response_errors}, {"unobserved", unobserved},
            {"observed_follow_ups", observed_follow_ups}, {"admission_waits", admission_waits}, {"wait_recoveries", wait_recoveries},
            {"rpc_admission_rejections", admission_rejections}, {"readiness_pending", readiness_pending}, {"recent", request_results},
            {"query_sample_count", durations.size()}, {"query_p50_ms", percentile(.5)}, {"query_p95_ms", percentile(.95)},
            {"model_attribution", "caller-reported-not-verified"}, {"task_outcome", "not-observed"}}}};
}
} // namespace shin::observer
