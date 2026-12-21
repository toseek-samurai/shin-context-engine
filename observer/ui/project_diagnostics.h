#pragma once
#include "language.h"
#include "monitor_connection.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <cctype>
#include <optional>
#include <string>
#include <vector>
#include "shin/observer/local_status.h"
#include "shin/observer/validation_diagnostic.h"

namespace shin::ui {
using Json = nlohmann::json;
using observer::ProjectState;
using observer::active_issue;
using observer::partial_coverage;
using observer::project_state;
using observer::quality_warning;

inline std::string text_field(const Json& row, const char* key, std::size_t limit = 160) {
    const auto value = row.find(key);
    if (value == row.end() || !value->is_string()) return {};
    auto text = value->get<std::string>();
    if (text.size() > limit) {
        auto end = limit;
        while (end && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
        text.resize(end);
        text += "…";
    }
    for (auto& c : text) if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
    return text;
}

// Codes are identifiers, never raw error messages or arbitrary payloads.
inline std::string error_code(const Json& row, const char* key) {
    const auto value = row.find(key);
    if (value == row.end() || !value->is_string()) return {};
    const auto code = value->get<std::string>();
    if (code.size() > 96 || !std::all_of(code.begin(), code.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    })) return "unclassified";
    return code;
}

inline std::optional<double> age_ms(const Json& row, const char* key, double display_elapsed = 0) {
    const auto value = row.find(key);
    if (value == row.end() || !value->is_number()) return {};
    const auto age = value->get<double>();
    if (!std::isfinite(age) || age < 0 || age > 1e15) return {};
    return age + std::max(0.0, display_elapsed);
}

inline std::string age_text(std::optional<double> age) {
    if (!age) return shin::ui::tr("unknown");
    if (*age < 1000) return shin::ui::tr("just now");
    if (*age < 60000) return std::to_string(static_cast<long long>(*age / 1000)) + shin::ui::tr(" s ago");
    if (*age < 3600000) return std::to_string(static_cast<long long>(*age / 60000)) + shin::ui::tr(" min ago");
    if (*age < 86400000) return std::to_string(static_cast<long long>(*age / 3600000)) + shin::ui::tr(" h ago");
    return std::to_string(static_cast<long long>(*age / 86400000)) + shin::ui::tr(" d ago");
}

struct ProjectTableLayout {
    static constexpr float row_height = 26;
    static constexpr float max_row_height = 68;
    static constexpr float header_height = 24;
    static constexpr float controls_height = 38;
    int page_size, pages;
    float table_height;
};

inline ProjectTableLayout project_table_layout(float available_height, int count,
        float row_height = ProjectTableLayout::row_height) {
    const auto height = std::isfinite(available_height) ? std::clamp(available_height, 0.0f, 1000.0f) : 0.0f;
    if (!std::isfinite(row_height)) row_height = ProjectTableLayout::row_height;
    row_height = std::clamp(row_height, ProjectTableLayout::row_height, ProjectTableLayout::max_row_height);
    const int capacity = std::clamp(static_cast<int>(std::floor(std::max(0.0f,
        height - ProjectTableLayout::header_height - ProjectTableLayout::controls_height) /
        row_height)), 1, 16);
    return {capacity, std::max(1, (std::clamp(count, 0, 16) + capacity - 1) / capacity),
        ProjectTableLayout::header_height + static_cast<float>(capacity) * row_height};
}

inline std::optional<double> resident_memory(const Json& residents, const std::string& root, bool connected) {
    if (!connected || !residents.is_array()) return {};
    for (const auto& row : residents) {
        if (text_field(row, "root", 4096) != root) continue;
        const auto bytes = row.find("rss_bytes");
        if (bytes != row.end() && bytes->is_number_unsigned()) return bytes->get<double>() / 1048576;
        if (bytes != row.end() && bytes->is_number_integer() && bytes->get<std::int64_t>() >= 0)
            return bytes->get<double>() / 1048576;
    }
    return {};
}

inline const char* state_text(ProjectState state) {
    switch (state) {
    case ProjectState::offline: return shin::ui::tr("Service offline");
    case ProjectState::checking: return shin::ui::tr("Checking files");
    case ProjectState::pending: return shin::ui::tr("Waiting for update");
    case ProjectState::retrying: return tr("Retrying check");
    case ProjectState::recovering: return shin::ui::tr("Recovering index");
    case ProjectState::blocked: return shin::ui::tr("Update blocked");
    case ProjectState::current:
    case ProjectState::standby: return tr("Ready");
    case ProjectState::verified_sources: return shin::ui::tr("Verified files");
    case ProjectState::stopped: return shin::ui::tr("Observation stopped");
    default: return shin::ui::tr("Unknown state");
    }
}

struct Explanation { std::string cause, next; };

inline Explanation explain(const std::string& code) {
    if (code == "refresh-timeout") return {
        tr("Verification took too long. Search is paused for this project."),
        tr("Shin will check again automatically. If the delay persists, copy the diagnostic report.")};
    if (code == "refresh-worker-disconnected" || code == "refresh-worker-failed") return {
        tr("Shin could not finish indexing this project. Search is paused until verification succeeds."),
        tr("Shin will retry automatically. If this repeats, copy the report. No project changes are needed.")};
    if (code == "snapshot-memory-budget-exceeded") return {
        tr("This project's index exceeds Shin's size limit. Closing other apps will not help."),
        tr("Check for a Shin update. If the limit persists, copy the report. Keep your project files intact.")};
    if (code == "storage-quota-exceeded") return {
        shin::ui::tr("Shin reached its service storage budget and could not save a new context version."),
        shin::ui::tr("Open Shin → Storage to review search caches outside projects and safe cleanup options.")};
    if (code == "storage-free-space-low") return {
        shin::ui::tr("There is not enough free disk space after reserving space for Shin. New context was not saved."),
        shin::ui::tr("Open Shin → Storage to review free space and search caches outside projects.")};
    if (code == "storage-full") return {
        shin::ui::tr("Shin cannot save data: disk space or a storage quota is exhausted."),
        shin::ui::tr("Free some disk space. The service will retry automatically.")};
    if (code == "storage-read-only") return {
        shin::ui::tr("The disk holding Shin data is read-only."),
        shin::ui::tr("Restore write access to the disk. The service will retry automatically.")};
    if (code == "access-denied") return {
        shin::ui::tr("The operating system denied Shin access to required files."),
        shin::ui::tr("Allow Shin to access its data and the project folder in system settings. The service will retry.")};
    if (code == "root-unavailable") return {
        shin::ui::tr("The project folder is unavailable."),
        shin::ui::tr("Connect the project disk or restore the folder to its original location. Shin will resume checking automatically.")};
    if (code == "incomplete-source-observation" || code == "refresh-incomplete-source" || code == "refresh-source-budget") return {
        shin::ui::tr("Shin could not process all source files within its limits. Incomplete context was not published."),
        shin::ui::tr("Shin will retry the check. If this persists, save a report for Shin support.")};
    if (code == "refresh-validation-failed" || code == "project-check-failed") return {
        shin::ui::tr("New context failed required checks. Previous data was preserved."),
        shin::ui::tr("Shin will check the project again after changes. If this persists, save a report for Shin support; check settings do not need changing.")};
    if (code == "writer-busy" || code == "project-busy" || code == "service-busy") return {
        shin::ui::tr("Another operation is using the resource; this does not imply index corruption."),
        shin::ui::tr("Shin will retry automatically after the current operation finishes.")};
    if (code.find("authority") != std::string::npos || code.find("grant") != std::string::npos ||
        code == "binding-invalid" || code == "binding-identity-changed" || code == "refresh-policy-invalid" ||
        code == "route-revision-conflict" || code == "refresh-engine-changed") return {
        shin::ui::tr("Project connection settings changed or could not be verified safely. Updates stopped."),
        shin::ui::tr("Save a diagnostic report for Shin support. Project data and settings are not replaced automatically.")};
    if (code.find("timeout") != std::string::npos || code == "service-response-expired") return {
        shin::ui::tr("No response arrived within the deadline. This does not imply damaged sources."),
        shin::ui::tr("Shin will retry the background check. Retry the query later; if delays persist, save a report for Shin support.")};
    if (code == "service-status-unavailable" || code == "service-unavailable" || code == "client-disconnected" ||
        code == "service-disconnected" || code == "service-connect-failed") return {
        shin::ui::tr("Monitor has no fresh service response. Retained data does not confirm current project state."),
        shin::ui::tr("Wait for reconnection. If this persists, check that Shin can run in the background in your operating system settings.")};
    if (code.find("stale") != std::string::npos || code == "refresh-not-current" || code == "refresh-superseded" ||
        code == "query-snapshot-changed" || code == "refresh-base-changed") return {
        shin::ui::tr("Sources changed; the index is not yet verified against the new files."),
        shin::ui::tr("Shin will update context automatically. Wait for the update to finish.")};
    return {shin::ui::tr("Shin could not complete the operation safely; the precise cause is unknown."),
        shin::ui::tr("Save a diagnostic report for Shin support. Manual changes to the index or service files are not needed.")};
}

inline std::string historical_code(const Json& project) {
    auto code = error_code(project, "last_error_code");
    if (code.empty() && active_issue(project)) code = error_code(project, "error_code");
    return code;
}

inline std::string validation_expected_path_text(const Json& diagnostic) {
    const auto paths = shin::observer::validation_failure_expected_paths(diagnostic);
    std::string result;
    for (const auto& path : paths) {
        if (!result.empty()) result += ", ";
        result += "«" + path + "»";
    }
    return result;
}

inline bool recovered(const Json& project) {
    return !active_issue(project) && (text_field(project, "phase") == "current" ||
        text_field(project, "last_completed_phase") == "current");
}

inline std::uint64_t count(const Json& row, const char* key) {
    const auto value = row.find(key);
    if (value == row.end() || !value->is_number_integer() ||
        (value->is_number_integer() && !value->is_number_unsigned() && value->get<std::int64_t>() < 0)) return 0;
    return value->get<std::uint64_t>();
}

enum class ProjectAdvisory { none, search, documentation };
struct DiagnosticOverview {
    std::string title, summary, next;
    ProjectAdvisory advisory = ProjectAdvisory::none;
};

struct ProjectPresentation {
    ProjectState state;
    bool partial, search_warning;
    std::uint64_t documentation_warnings;
    bool status_updating = false;

    bool searchable() const { return state == ProjectState::current || state == ProjectState::standby || state == ProjectState::verified_sources; }
    bool advisory() const { return search_warning || documentation_warnings != 0; }
    bool notice() const { return state != ProjectState::blocked && (partial || advisory()); }
};

inline ProjectPresentation project_presentation(const Json& project, bool connected) {
    return {project_state(project, connected), connected && partial_coverage(project),
        connected && quality_warning(project), connected ? count(project, "documentation_warnings") : 0};
}

inline ProjectPresentation project_presentation(const Json& project, const MonitorConnection& connection) {
    if (connection.updating()) return {ProjectState::checking, false, false, 0, true};
    return project_presentation(project, connection.connected());
}

inline const char* service_connection_label(const MonitorConnection& connection) {
    if (connection.connected()) return tr("Service connected");
    return connection.updating() ? tr("Updating status") : tr("Service offline");
}

struct ProjectAvailability { std::size_t ready = 0, blocked = 0, notices = 0; };

inline ProjectAvailability project_availability(const Json& projects, bool connected) {
    ProjectAvailability result;
    if (!connected || !projects.is_array()) return result;
    for (const auto& row : projects) {
        const auto presentation = project_presentation(row, true);
        if (presentation.searchable()) ++result.ready;
        if (presentation.state == ProjectState::blocked) ++result.blocked;
        if (presentation.notice()) ++result.notices;
    }
    return result;
}

inline const char* search_warning_summary() {
    return shin::ui::tr("Some search checks missed expected evidence. Verified current context remains available.");
}

inline std::string documentation_warning_summary(std::uint64_t warnings) {
    return std::string(shin::ui::tr("Broken documentation links: ")) + std::to_string(warnings) +
        ". " + shin::ui::tr("Available context remains usable.");
}

inline std::vector<std::string> additional_advisory_summaries(const ProjectPresentation& presentation, const DiagnosticOverview& primary) {
    std::vector<std::string> result;
    if (!presentation.searchable()) return result;
    if (presentation.search_warning && primary.advisory != ProjectAdvisory::search)
        result.push_back(search_warning_summary());
    if (presentation.documentation_warnings && primary.advisory != ProjectAdvisory::documentation)
        result.push_back(documentation_warning_summary(presentation.documentation_warnings));
    return result;
}

inline DiagnosticOverview diagnostic_overview(const Json& project, const ProjectPresentation& presentation) {
    const auto state = presentation.state;
    if (presentation.status_updating)
        return {tr("Updating status"), tr("Waiting for a fresh service response."), {}};
    if (presentation.searchable() && project.contains("source_coverage") &&
        project.at("source_coverage").is_object() &&
        text_field(project.at("source_coverage"), "reason") == "source-observation-limited")
        return {shin::ui::tr("Context partially available"),
            shin::ui::tr("Configured source limits were reached. Only unchanged, verified files from the approved context are available."),
            shin::ui::tr("You can use the available context. Review source scope and limits to restore full coverage.")};
    if (presentation.searchable() && project.contains("source_coverage") &&
        project.at("source_coverage").is_object() &&
        text_field(project.at("source_coverage"), "reason") == "profile-revision-pending")
        return {shin::ui::tr("Context partially available"), shin::ui::tr("The new file inventory has not passed checks yet. Verifiable files from the previous version remain available."),
            shin::ui::tr("You can use the available context. See profile diagnostics for the coverage gap.")};
    if (presentation.searchable() && project.contains("source_coverage") &&
        project.at("source_coverage").is_object() && count(project.at("source_coverage"), "redacted_files") > 0)
        return {shin::ui::tr("Partial source coverage"),
            std::string(shin::ui::tr("Files with hidden lines: ")) + std::to_string(count(project.at("source_coverage"), "redacted_files")) +
                ". " + shin::ui::tr("Search and reading remain available for the other lines."),
            shin::ui::tr("Review the listed files and scanner rules if the hidden lines affect your task.")};
    if (presentation.searchable() && presentation.search_warning)
        return {shin::ui::tr("Ready with search warnings"),
            search_warning_summary(), shin::ui::tr("Review the search diagnostics. The warning clears when the checks pass."),
            ProjectAdvisory::search};
    if (presentation.searchable() && presentation.documentation_warnings)
        return {shin::ui::tr("Ready with documentation warnings"),
            documentation_warning_summary(presentation.documentation_warnings),
            shin::ui::tr("Fix the links when convenient. Shin will clear the warning automatically."), ProjectAdvisory::documentation};
    switch (state) {
    case ProjectState::offline: return {shin::ui::tr("Service offline"), shin::ui::tr("Previous data was retained but is not currently verified."), shin::ui::tr("Waiting for a fresh service response.")};
    case ProjectState::verified_sources:
        return {tr("Search available during indexing"),
                tr("Shin can search verified unchanged files. New files, edits and relationships may be missing."),
                tr("Ask a question now. Shin checks changes in the background.")};
    case ProjectState::current:
        return {state_text(state), tr("Checks passed. Shin is ready to answer project queries."), tr("No action needed.")};
    case ProjectState::standby:
        return {state_text(state), tr("Shin watches this folder. The first search may take a little longer."), tr("No action needed.")};
    case ProjectState::checking: return {shin::ui::tr("Checking changes"), shin::ui::tr("Shin is comparing files with the latest context version."), shin::ui::tr("The check will finish automatically.")};
    case ProjectState::pending:
        if (text_field(project, "phase") == "current" && text_field(project, "query_phase") == "preparing")
            return {shin::ui::tr("Preparing search"), shin::ui::tr("The latest check finished. Search data is loading."), shin::ui::tr("Preparation will finish automatically.")};
        return {shin::ui::tr("Updating context"), shin::ui::tr("The new version is not ready to serve yet."), shin::ui::tr("Shin will verify it before publication.")};
    case ProjectState::retrying: {
        const auto detail = explain("refresh-timeout");
        return {tr("Retrying check"), detail.cause, detail.next};
    }
    case ProjectState::recovering: return {shin::ui::tr("Recovering index"), shin::ui::tr("Shin is rebuilding service data. Sources stay unchanged."), shin::ui::tr("Recovery runs automatically.")};
    case ProjectState::stopped: return {shin::ui::tr("Observation stopped"), shin::ui::tr("Context freshness is not being checked right now."), shin::ui::tr("Review the project connection in the full report.")};
    case ProjectState::unknown: return {shin::ui::tr("Waiting for status"), shin::ui::tr("The service has not reported a project check result yet."), shin::ui::tr("Wait for the next service response.")};
    case ProjectState::blocked: break;
    }
    auto code = error_code(project, "error_code");
    if (code.empty()) code = historical_code(project);
    const auto reason = shin::observer::validation_failure_reason(project.value("validation_diagnostic", Json()));
    if (code == "refresh-worker-disconnected" || code == "refresh-worker-failed" ||
        code == "snapshot-memory-budget-exceeded") {
        const auto detail = explain(code);
        return {code == "snapshot-memory-budget-exceeded" ? tr("Index size limit") : tr("Indexing interrupted"),
                detail.cause, detail.next};
    }
    if (code == "storage-quota-exceeded") return {shin::ui::tr("Shin storage budget reached"),
        shin::ui::tr("The service could not save a new context version."), shin::ui::tr("Open Shin → Storage to review caches outside projects.")};
    if (code == "storage-free-space-low") return {shin::ui::tr("Free disk space needed"),
        shin::ui::tr("Shin preserved the disk reserve and did not publish a new context version."),
        shin::ui::tr("Open Shin → Storage to review free space and caches outside projects.")};
    if ((code == "refresh-validation-failed" || code == "project-check-failed") && reason == "secret-like-source-content")
        return {shin::ui::tr("Possible secret in sources"), shin::ui::tr("Context unavailable: secret detection triggered. The previous version was preserved."),
            shin::ui::tr("Review the scanner finding. Keep protection enabled; Shin will update automatically after correction.")};
    if ((code == "refresh-validation-failed" || code == "project-check-failed") && reason == "missing-required-path") {
        const auto path = validation_expected_path_text(project.value("validation_diagnostic", Json()));
        const auto summary = path.empty()
            ? shin::ui::tr("Required material was not found in search results. This does not mean the file is missing on disk.")
            : shin::ui::tr("Required material ") + path + shin::ui::tr(" was not found in search results. This does not mean the file is missing on disk.");
        return {shin::ui::tr("Search check failed"), shin::ui::tr("Context unavailable. ") + summary + shin::ui::tr(" The previous version was preserved."),
            shin::ui::tr("Shin will check the project again after changes. If the file is present, save a report for Shin support; check settings do not need changing.")};
    }
    if (code == "storage-full") return {shin::ui::tr("Insufficient space"), shin::ui::tr("Shin cannot save a new context version."), shin::ui::tr("Free some space. Shin will retry.")};
    if (code == "root-unavailable") return {shin::ui::tr("Folder unavailable"), shin::ui::tr("Shin cannot read project files."), shin::ui::tr("Connect the disk or restore the project folder.")};
    if (code == "invalid-project-exclusions" || code == "unsafe-project-exclusions") return {
        shin::ui::tr("Review project exclusions"), shin::ui::tr("Shin could not apply the project ignore rules."),
        shin::ui::tr("Review the reported .gitignore or root .shinignore and its rules.")};
    if (code == "refresh-validation-failed" || code == "project-check-failed") return {
        shin::ui::tr("Check failed"), shin::ui::tr("Context unavailable. The previous version was preserved.") +
            (reason.empty() ? std::string{} : shin::ui::tr(" Reason: ") + reason + "."),
        shin::ui::tr("Shin will check the project again after changes. If this persists, save a report for Shin support; check settings do not need changing.")};
    if (code.find("timeout") != std::string::npos) return {shin::ui::tr("Check delayed"), shin::ui::tr("The operation exceeded its deadline."), shin::ui::tr("Shin will retry the check automatically.")};
    return {shin::ui::tr("Needs attention"), shin::ui::tr("Shin paused updates to avoid serving unverified context."),
        shin::ui::tr("Open the report for the cause and next step.")};
}

inline DiagnosticOverview diagnostic_overview(const Json& project, bool connected) {
    return diagnostic_overview(project, project_presentation(project, connected));
}

enum class RecoveryAction { none, profile, search, storage, folder, report, updates };
struct RecoveryOptions {
    bool automatic = false;
    RecoveryAction action = RecoveryAction::none;
    std::string title, next;
};

inline RecoveryOptions recovery_options(const Json& project, bool connected) {
    if (!connected) return {};
    if (text_field(project, "phase") == "stopped") return {false, RecoveryAction::report,
        tr("Action needed"), tr("Review the project connection in the full report.")};
    const auto state = project_state(project, true);
    const auto coverage = project.value("source_coverage", Json());
    const bool limited = coverage.is_object() && text_field(coverage, "reason") == "source-observation-limited";
    const bool has_hidden_lines = coverage.is_object() && count(coverage, "redacted_files") > 0;
    const bool secret_finding = shin::observer::validation_failure_reason(project.value("validation_diagnostic", Json())) == "secret-like-source-content";
    if ((state == ProjectState::current || state == ProjectState::standby) &&
        !active_issue(project) && !quality_warning(project) && !limited && !has_hidden_lines) return {};
    auto code = error_code(project, "error_code");
    if (code.empty() && active_issue(project)) code = historical_code(project);
    const auto overview = diagnostic_overview(project, true);
    if (state == ProjectState::verified_sources) return {};
    if (state == ProjectState::retrying)
        return {true, RecoveryAction::report, tr("Automatic recovery"), overview.next};
    if (state == ProjectState::blocked && code == "snapshot-memory-budget-exceeded")
        return {false, RecoveryAction::updates, tr("Updates"), overview.next};
    if (state == ProjectState::blocked && (code == "refresh-worker-disconnected" || code == "refresh-worker-failed"))
        return {true, RecoveryAction::report, tr("Automatic recovery"), overview.next};
    if ((state == ProjectState::current || state == ProjectState::standby) && has_hidden_lines && !limited)
        return {false, RecoveryAction::folder, tr("Coverage details"), overview.next};
    if (code == "route-revision-conflict") return {false, RecoveryAction::profile,
        tr("Review required"), tr("Review project changes before accepting them. Shin keeps the existing approvals until you decide.")};
    if (code == "invalid-project-exclusions" || code == "unsafe-project-exclusions")
        return {false, RecoveryAction::folder, tr("Action needed"), overview.next};
    if (code == "storage-quota-exceeded" || code == "storage-free-space-low" || code == "storage-full" || code == "storage-read-only")
        return {false, RecoveryAction::storage, tr("Action needed"), explain(code).next};
    if (code == "access-denied" || code == "root-unavailable" || code == "source-io-error" ||
        code == "incomplete-source-observation" || code == "refresh-incomplete-source" || code == "refresh-source-budget" ||
        limited || has_hidden_lines || secret_finding)
        return {false, RecoveryAction::folder, tr("Action needed"),
            code == "incomplete-source-observation" || code == "refresh-incomplete-source" || code == "refresh-source-budget" ?
            tr("Review the reported source counts and limits. A root .shinignore can exclude files outside the intended search scope.") :
            code.empty() || secret_finding ? overview.next : explain(code).next};
    if (quality_warning(project) || code == "refresh-validation-failed" || code == "project-check-failed")
        return {false, RecoveryAction::search, tr("Review required"), overview.next};
    // Only known technical retries qualify. An unfamiliar or authority-related
    // refusal must never promise that a reset or repeated attempts can fix it.
    const bool transient = code == "project-updating" || code == "refresh-timeout" || code == "refresh-suspended" ||
        code == "refresh-superseded" || code == "file-changed-during-verification" || code == "refresh-not-current" ||
        code == "stale-index" || code == "worktree-not-current" || code == "query-snapshot-changed" ||
        code == "writer-busy" || code == "project-busy" || code == "service-busy";
    if (state != ProjectState::stopped && (transient || state == ProjectState::pending ||
        state == ProjectState::checking || state == ProjectState::recovering))
        return {true, RecoveryAction::report, tr("Automatic recovery"),
            tr("Shin is retrying in the background. You can keep working. If recovery keeps failing, copy the diagnostic report.")};
    if (active_issue(project) || state == ProjectState::stopped)
        return {false, RecoveryAction::report, tr("Action needed"), explain(code).next};
    return {};
}

inline const Json* retained_project(const Json& project, const Json& history) {
    const auto rows = history.find("projects");
    if (history.value("status", "") != "ready" || rows == history.end() || !rows->is_array()) return nullptr;
    for (const auto& row : *rows)
        if (text_field(row, "id", 96) == text_field(project, "id", 96)) return &row;
    return nullptr;
}

inline std::string diagnostic_history_status(const Json& project, bool connected) {
    if (!connected) return shin::ui::tr("Currently offline");
    if (active_issue(project)) return shin::ui::tr("Issue still active");
    if (!historical_code(project).empty()) return recovered(project) ? shin::ui::tr("Checks recovered") : shin::ui::tr("Recovery not confirmed yet");
    if (!project.contains("failures") || !project.at("failures").is_number_integer()) return shin::ui::tr("Previous check details unavailable");
    return count(project, "failures") ? shin::ui::tr("Previous failure reasons were not retained") : shin::ui::tr("No check failures recorded");
}

// Shared geometry for an icon and its adjacent counter. Both use one row center.
inline float centered_item_y(float row_height, float item_height) {
    return std::floor((row_height - item_height) / 2);
}

// Explicit allowlist: never serialize the service reply, events, usage or last_result.
inline std::string diagnostic_summary(const Json& project, const Json& service,
                                      const MonitorConnection& connection, const std::string& monitor_version) {
    const auto telemetry = service.value("telemetry", Json::object());
    const bool connected = connection.connected();
    const auto last_connection_code = error_code(Json{{"code", connection.last_error()}}, "code");
    Json summary{{"schema_version", "shin.monitor-diagnostic.v1"},
        {"project", text_field(project, "name")}, {"project_id", text_field(project, "id", 96)},
        {"root", text_field(project, "root", 768)}, {"monitor_version", text_field(Json{{"version", monitor_version}}, "version", 64)},
        {"observer_version", text_field(service, "version", 64)}, {"core_version", text_field(service, "core_version", 64)},
        {"connected", connected}, {"phase", text_field(project, "phase", 64)},
        {"last_completed_phase", text_field(project, "last_completed_phase", 64)},
        {"active_issue_last_observed", active_issue(project)}, {"error_code", error_code(project, "error_code")},
        {"last_error_code", historical_code(project)}, {"connection_code", connected ? "" : last_connection_code},
        {"connection_state", connected ? "connected" : connection.updating() ? "updating" : "offline"},
        {"last_connection_code", last_connection_code}, {"consecutive_poll_failures", connection.consecutive_failures()},
        {"authority", text_field(project, "authority", 96)}};
    summary["documentation_warnings"] = count(project, "documentation_warnings");
    summary["active_refresh_stage"] = error_code(project, "active_refresh_stage");
    summary["last_timeout_stage"] = error_code(project, "last_timeout_stage");
    summary["refresh_pressure"] = error_code(service, "refresh_pressure");
    summary["refresh_pair_refusal"] = error_code(service, "refresh_pair_refusal");
    if (quality_warning(project)) summary["quality_warning"] = {{"state", "degraded"},
        {"diagnostic", shin::observer::bounded_validation_diagnostic(project.at("quality_warning").value("diagnostic", Json()))}};
    const auto validation = shin::observer::bounded_validation_diagnostic(project.value("validation_diagnostic", Json()));
    if (!validation.is_null()) summary["validation_diagnostic"] = validation;
    if (project.contains("source_coverage") && project.at("source_coverage").is_object()) {
        const auto& coverage = project.at("source_coverage");
        summary["redacted_files"] = count(coverage, "redacted_files");
        summary["source_coverage"] = {{"state", text_field(coverage, "state", 64)},
            {"reason", text_field(coverage, "reason", 64)}};
        const auto counts = coverage.find("source_counts");
        if (counts != coverage.end() && counts->is_object())
            for (const auto* key : {"documents", "source_facts", "candidate_files", "capped_files", "skipped_files"})
                summary["source_coverage"]["source_counts"][key] = count(*counts, key);
    }
    for (const auto* key : {"ticks", "publications", "preparations", "failures", "recoveries", "superseded_refreshes"})
        summary[key] = project.contains(key) ? Json(count(project, key)) : Json(nullptr);
    const auto history = telemetry.value("history", Json::object());
    Json retained;
    for (const auto& row : history.value("projects", Json::array()))
        if (text_field(row, "id", 96) == text_field(project, "id", 96)) retained = row;
    for (const auto* key : {"requests", "errors", "unobserved"})
        summary[std::string("retained_") + key] = history.value("status", "") == "ready" && retained.is_object() ? Json(count(retained, key)) : Json(nullptr);
    const auto captured = age_ms(telemetry, "captured_at_ms");
    summary["captured_at_ms"] = captured ? Json(*captured) : Json(nullptr);
    for (const auto* key : {"last_success_age_ms", "activity_age_ms", "last_check_age_ms"}) {
        const auto age = age_ms(project, key);
        summary[key] = age ? Json(*age) : Json(nullptr);
    }
    const auto success = age_ms(project, "last_success_age_ms");
    summary["estimated_last_success_at_ms"] = captured && success ? Json(*captured - *success) : Json(nullptr);
    const auto duration = age_ms(project, "last_tick_ms");
    summary["last_tick_ms"] = duration ? Json(*duration) : Json(nullptr);
    return summary.dump(2);
}
} // namespace shin::ui
