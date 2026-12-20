#include "../ui/project_search_history.h"
#include "../ui/service_activity.h"
#include <cassert>
#include <iostream>

int main() try {
    using nlohmann::json;
    using shin::ui::request_timing;
    using shin::ui::project_search_history;
    json mixed{{"uptime_ms", 10000}, {"request_metrics", {{"recent", json::array({
        {{"project_id", "chosen"}, {"method", "query"}, {"elapsed_ms", 9800}, {"service_duration_ms", 10}},
        {{"project_id", "other"}, {"method", "query"}}, {{"method", "query"}},
        {{"project_id", "chosen"}, {"method", "query"}, {"stage", "admission"}},
        {{"project_id", "chosen"}, {"method", "query"}, {"purpose", "diagnostic"}},
        {{"project_id", "chosen"}, {"method", "read"}}})}, {"recent_truncated", true}}},
        {"history", {{"status", "ready"}, {"request_cohorts_truncated", true}}}};
    const auto live = project_search_history(mixed, "chosen");
    assert(live.available && live.partial && !live.retained && live.searches == 1 && live.diagnostic == 1);
    assert(live.recent.size() == 1 && live.recent[0].age_ms == 200 && live.mean_ms == 10);
    assert(!project_search_history(mixed, "absent").available);
    assert(!project_search_history(mixed, "").available);
    assert(!project_search_history(nullptr, "chosen").available);
    auto& saved = mixed["history"];
    saved["captured_at_ms"] = 86400000;
    saved["project_searches_truncated"] = false;
    saved["project_searches"] = json::array({
        {{"id", "other"}, {"searches", 0}, {"errors", 0}, {"diagnostic", 2}, {"recent", json::array()}},
        {{"id", "chosen"}, {"searches", 3}, {"errors", 1}, {"diagnostic", 7}, {"mean_ms", 110},
         {"recent", json::array({json::array({0, 20, false}), json::array({60000, nullptr, true}),
                                 json::array({86399900, 200, false})})}}});
    const auto history = project_search_history(mixed, "chosen");
    assert(history.available && history.retained && !history.partial && history.searches == 3 && history.errors == 1);
    assert(history.diagnostic == 7 && history.mean_ms == 110 && history.recent.size() == 3);
    assert(history.recent[0].age_ms == 86400000 && history.recent[2].age_ms == 100);
    assert(history.recent[1].error && !history.recent[1].ms && history.recent[2].ms == 200);
    assert(project_search_history(mixed, "other").searches == 0);
    assert(project_search_history(mixed, "absent").available);
    saved["project_searches_truncated"] = true;
    assert(!project_search_history(mixed, "absent").available);
    assert(project_search_history(mixed, "chosen").available);
    auto& selected = saved["project_searches"][1];
    selected["recent"][2][0] = 86400001;
    assert(!project_search_history(mixed, "chosen").available);
    selected["recent"][2][0] = 1;
    assert(!project_search_history(mixed, "chosen").available);
    selected["recent"] = json::array();
    assert(!project_search_history(mixed, "chosen").available);
    saved["status"] = "unavailable";
    assert(!project_search_history(mixed, "chosen").retained);
    assert(shin::ui::service_activity_lines(json::object()).empty());
    json activity{{"activity", {{"schema_version","shin.service-activity.v1"},
        {"calls",{{"query",2},{"inspect",1},{"read",3},{"status",4}}},
        {"diagnostic",1},{"uncorrelated",2},{"reported_sessions",64},{"sessions_truncated",true}}}};
    auto lines = shin::ui::service_activity_lines(activity);
    assert(lines.size() == 5 && lines[3].find("64+") != std::string::npos);
    activity["activity"]["models"] = {{"fixture-model", std::uint64_t{2}}};
    activity["activity"]["model_unknown"] = 3;
    activity["activity"]["model_overflow"] = 1;
    lines = shin::ui::service_activity_lines(activity);
    assert(lines.size() == 5 && lines[4].find("fixture-model 2") != std::string::npos);
    assert(lines[4].find("unknown: 3") != std::string::npos);
    activity["activity"]["calls"]["query"] = -1;
    assert(shin::ui::service_activity_lines(activity).empty());
    json mcp{{"mcp_activity", {{"schema_version", "shin.mcp-activity.v1"}, {"status", "ready"},
        {"attempts", 9}, {"calls", {{"query", 2}, {"read", 1}, {"status", 3}, {"projects", 2}, {"help", 1}}},
        {"outcomes", {{"success", 7}, {"tool-error", 1}, {"unfinished", 1}}}, {"coverage_start_ms", 1792920000000LL}}}};
    auto mcp_lines = shin::ui::service_activity_lines(mcp);
    assert(mcp_lines.size() == 6 && mcp_lines[0].find("9") != std::string::npos && mcp_lines[0].find("3") != std::string::npos);
    shin::ui::set_language(shin::ui::Language::ru);
    assert(shin::ui::service_activity_lines(mcp)[0].find("Обращения MCP") != std::string::npos);
    shin::ui::set_language(shin::ui::Language::en);
    mcp["mcp_activity"]["calls"]["query"] = -1;
    assert(shin::ui::service_activity_lines(mcp).empty());
    mcp["mcp_activity"]["status"] = "unavailable";
    assert(shin::ui::service_activity_lines(mcp).size() == 1);
    activity["activity"]["calls"]["query"] = "2";
    assert(shin::ui::service_activity_lines(activity).empty());
    const auto cohort = [](int requests, double worker, int measured, const char* purpose, const char* reader) {
        return json::array({"root", "query", purpose, reader, requests, 0, measured, worker + 100, worker + 100,
            worker, worker, nullptr, worker / 2, worker / 2, 2, nullptr, measured, 0, measured, measured, measured, 0});
    };
    json data{{"history", {{"status", "ready"}, {"request_cohorts", json::array({
        cohort(100, 10, 100, "unclassified", "warm"), cohort(10, 100, 1, "diagnostic", "cold")})}}}};
    auto result = request_timing(data, true, 0);
    assert(result.requests == 110 && result.worker.count == 101);
    assert(std::abs(result.worker.value().value_or(-1) - 1100.0 / 101) < .001);
    assert(result.phases[0].count == 0 && !result.phases[0].value());
    assert(result.phases[1].count == 101 && result.readers[1].requests == 10);
    assert(request_timing(data, true, 1).requests == 100);
    assert(request_timing(data, true, 2).requests == 10);
    data["history"]["request_cohorts_truncated"] = true;
    assert(request_timing(data, true, 0).truncated);
    data["history"]["request_cohorts"][0][16] = 101;
    assert(request_timing(data, true, 0).invalid);
    assert(request_timing(data, true, 0).requests == 10);
    data["history"]["status"] = "unavailable";
    assert(!request_timing(data, true, 0).available);
    assert(!request_timing(json::object(), true, 0).available);
    data["request_metrics"]["recent"] = json::array({
        {{"method", "query"}, {"outcome", "response-ready"}, {"duration_ms", 25}, {"service_duration_ms", 150},
         {"reader_state", "warm"}, {"purpose", "diagnostic"}, {"phase_ms", {{"source", 15}, {"admission", -1}}}},
        {{"method", "query"}, {"duration_ms", nullptr}}, {{"method", "inspect"}, {"duration_ms", 900}}
    });
    result = request_timing(data, false, 0);
    assert(result.requests == 2 && result.worker.count == 1 && result.worker.value() == 25);
    assert(result.service.count == 1 && result.readers[2].requests == 1);
    assert(!result.phases[0].value() && result.phases[2].value() == 15);
    assert(request_timing(data, false, 1).requests == 1);
    assert(!request_timing(data, false, 0).truncated);
    data["request_metrics"]["recent_truncated"] = true;
    assert(request_timing(data, false, 0).truncated);
    std::cout << "weighted timing, missing data, filters and bounds passed\n";
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
