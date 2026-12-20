#pragma once

#include "request_timing.h"
#include "retained_charts.h"

namespace shin::ui {
// A search is one executed query. Admission attempts, reads and explicitly
// diagnostic searches do not affect the user's counts or response curve.
struct ProjectSearchSample {
    std::optional<double> ms;
    std::optional<double> age_ms;
    bool error;
};
struct ProjectSearchHistory {
    bool retained = false, available = false, partial = false;
    std::uint64_t searches = 0, errors = 0, diagnostic = 0;
    std::optional<double> mean_ms;
    std::vector<ProjectSearchSample> recent;
};

inline ProjectSearchHistory project_search_history(const nlohmann::json& telemetry, std::string_view project) {
    using Json = nlohmann::json;
    ProjectSearchHistory result;
    if (project.empty() || !telemetry.is_object()) return result;
    const auto matches = [project](const Json& row, const char* key) {
        const auto id = row.find(key);
        return id != row.end() && id->is_string() && id->get_ref<const std::string&>() == project;
    };
    const auto duration = [](const Json& value) {
        TimingMean sample;
        sample.add(value);
        return sample.value();
    };
    const auto history = telemetry.find("history");
    if (history != telemetry.end() && history->is_object() && history->value("status", Json()) == "ready" &&
        history->contains("project_searches")) {
        const auto& projects = history->at("project_searches");
        const auto captured = telemetry_count(history->value("captured_at_ms", Json()));
        if (!captured || !projects.is_array() || projects.size() > 16) return {};
        result.retained = true;
        for (const auto& row : projects) {
            if (!matches(row, "id")) continue;
            const auto count = timing_count(row.value("searches", Json()));
            const auto errors = timing_count(row.value("errors", Json()));
            const auto diagnostic = timing_count(row.value("diagnostic", Json()));
            const auto points = row.find("recent");
            if (!count || !errors || !diagnostic || *errors > *count || points == row.end() ||
                !points->is_array() || points->size() != std::min<std::uint64_t>(24, *count)) return {};
            result.available = true;
            result.searches = *count;
            result.errors = *errors;
            result.diagnostic = *diagnostic;
            result.mean_ms = duration(row.value("mean_ms", Json()));
            double last = 0;
            for (const auto& point : *points) {
                if (!point.is_array() || point.size() != 3 || !point[2].is_boolean()) return {};
                const auto at = telemetry_count(point[0]);
                if (!at || *at < last || *at > *captured) return {};
                result.recent.push_back({duration(point[1]), *captured - *at, point[2].get<bool>()});
                last = *at;
            }
            return result;
        }
        // An omitted project is unknown, never a measured zero.
        result.available = history->value("project_searches_truncated", Json()) == false;
        return result;
    }

    // History can be disabled, starting, or from another capture. Keep the
    // fallback and its counters entirely within the recent service sample.
    const auto metrics = telemetry.find("request_metrics");
    if (metrics == telemetry.end() || !metrics->is_object()) return result;
    const auto rows = metrics->find("recent");
    if (rows == metrics->end() || !rows->is_array() || rows->size() > 64) return result;
    const auto uptime = telemetry_count(telemetry.value("uptime_ms", Json()));
    result.partial = metrics->value("recent_truncated", Json(false)) == true;
    TimingMean mean;
    for (const auto& row : *rows) {
        if (!matches(row, "project_id") ||
            row.value("method", Json()) != "query" || row.value("stage", Json()) == "admission") continue;
        if (row.value("purpose", Json()) == "diagnostic") { ++result.diagnostic; continue; }
        const bool error = row.value("outcome", Json()) == "response-error";
        ++result.searches;
        if (error) ++result.errors;
        const auto at = telemetry_count(row.value("elapsed_ms", Json()));
        const auto ms = row.value("service_duration_ms", Json());
        mean.add(ms);
        result.recent.push_back({duration(ms), uptime && at && *at <= *uptime ?
            std::optional<double>(*uptime - *at) : std::nullopt, error});
    }
    if (result.recent.size() > 24) result.recent.erase(result.recent.begin(), result.recent.end() - 24);
    result.mean_ms = mean.value();
    result.available = result.searches || !result.partial;
    return result;
}

} // namespace shin::ui
