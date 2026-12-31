#pragma once
#include "observer.h"
#include <chrono>
#include <vector>
#include <algorithm>

namespace shin::context { struct PreloadedSourceCache; }

namespace shin::observer {
// Caller-reported identifier, never inferred from a shared process or used for authority.
inline bool valid_reported_model(const std::string& value) {
    return !value.empty() && value.size() <= 64 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '.' || c == '-' || c == '_' || c == ':' || c == '/';
    });
}
class LocalQuerySession;
class LocalRefreshSession;
class LocalCoordinator;
// Private worker exchange, lifetime bounded by one running service. Never
// loaded from telemetry, enrollment, project input or a public RPC request.
struct LocalLiveQualification {
    std::string prior;
    std::string verified;
    bool reused = false;
    // Scheduling only. A new reader must still establish its own source proof.
    bool allow_parallel_audit = false;
    bool parallel_audit_used = false;
    bool allow_cache_overlap = false;
    double cache_overlap_ms = 0;
    std::shared_ptr<shin::context::PreloadedSourceCache> cold_cache;
    double source_audit_ms = 0;
    std::string startup_snapshot;
    // Only a replacement reader can wait here. The service supplies the
    // committed snapshot and the matching live qualification on its own pipe.
    using WarmCache = std::function<void(std::chrono::steady_clock::time_point)>;
    std::function<std::pair<std::string, std::string>(const WarmCache&)> await_publication;
    std::string committed_cache_seal;
    // Only for a partial read after a complete stale observation of this head.
    std::string selection_inventory;
    std::string selection_edits;
};
struct LocalProjectRequest {
    std::string command;
    fs::path root;
    fs::path home;
    std::optional<fs::path> profile_dir;
    bool profile_dir_explicit = false;
    bool manage_index = false;
    std::optional<fs::path> observer_config;
    std::optional<std::string> marker;
    std::string query;
    std::string path;
    std::string record;
    std::string snapshot;
    Json source_range;
    std::string inspect_symbol;
    std::string inspect_cursor;
    Json inspect_analysis;
    std::string profile_revision;
    std::string profile_review_token;
    std::string marker_revision;
    std::string config_revision;
    bool diagnostic = false;
    bool wait_for_ready = true; // MCP status probes observe cold preparation without waiting.
    std::uint64_t readiness_wait_ms = 0; // Optional query admission budget; bounded by the native service.
    // Optional opaque telemetry only; never used for project authority.
    std::string session_id, parent_request_id, model_id;
    std::string task_id, intent;
    Json session_draft;
    std::string session_task;
    std::string expected_revision;
    // Local adapter telemetry callback; no authority and never accepted from wire/CLI.
    std::function<void(const std::string&)> observe_request_id;
    // Internal reconciliation token, never accepted from a CLI argument.
    std::string maintenance_worktree;
    std::string maintenance_root_identity;
    std::string maintenance_workspace_identity;
    std::optional<std::uint64_t> maintenance_lifecycle_revision;
    std::function<bool()> maintenance_stop;
    // Optional bounded stage observation (refresh and final reader verification); never authority.
    std::function<void(const std::string&)> maintenance_progress;
    // Session workers need the verified snapshot and guards, not source search.
    // Internal only; never accepted from CLI or RPC JSON.
    bool prepare_session_only = false;
    // Private resident preparation hook, never accepted from CLI or RPC JSON.
    std::shared_ptr<LocalQuerySession>* query_session = nullptr;
    // Process-owned background continuation, never imported from CLI/RPC/state.
    std::shared_ptr<LocalRefreshSession>* refresh_session = nullptr;
    // Private coordinator hint. It can only abandon checkpoint reuse.
    bool maintenance_change = false;
    LocalLiveQualification* live_qualification = nullptr;
};

// Single-threaded CLI adapter over native Core/Observer commands.
Json local_project(const LocalProjectRequest& request);
// Observational watch state, never project/publication authority.
Json local_watch_status(const fs::path& directory);
Json watch_local_project(const LocalProjectRequest& request, std::uint64_t samples,
                         const std::function<bool()>& stopped);
struct LocalEnrollmentHooks {
    std::function<std::vector<LocalProjectRequest>()> read;
    std::function<void(const LocalProjectRequest&, const std::string&, unsigned retry_after_ms)> report;
    std::function<void(const fs::path&)> removed;
    std::function<void(const fs::path&, bool)> preparing;
    // A private, already published generation may qualify in its first
    // read-only resident. The normal serial writer owns every fallback.
    std::function<void(const LocalProjectRequest&, const std::string&, std::uint64_t)> start_reader;
    std::function<bool(const fs::path&)> reader_starting;
};
using LocalRefresh = std::function<Json(const LocalProjectRequest&)>;
// Validated pending reads may wake the ordinary background publisher. This is
// scheduling only; no query executes refresh or grants publication authority.
using LocalReaderDemand = std::function<std::vector<fs::path>()>;
Json watch_local_projects(const LocalProjectRequest& request, const std::vector<fs::path>& roots,
                          std::uint64_t samples, const std::function<bool()>& stopped,
                          const std::function<void()>& service_poll = {}, const LocalEnrollmentHooks& enrollment = {},
                          const std::function<void(const fs::path&, const Json&)>& report = {},
                          const LocalRefresh& refresh = {}, const LocalReaderDemand& reader_demand = {},
                          LocalCoordinator* coordinator = nullptr,
                          const std::function<void(std::chrono::steady_clock::time_point)>& service_wait = {});
} // namespace shin::observer
