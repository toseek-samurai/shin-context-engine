#include "shin/observer/local_rpc.h"
#include "../src/local_sessions.h"
#include <iostream>
using namespace shin::observer;
namespace {
void check(bool value) { if (!value) throw std::runtime_error("RPC regression"); }
template<class F> void refused(const char* code, F action) {
    try { action(); } catch (const Error& error) { check(error.code == code); return; }
    throw std::runtime_error("unexpected RPC acceptance");
}
}
int main() try {
    Json session{{"continuation_ready",false},{"review_required",true},{"next_actions",Json::array({
        {{"code","rebuild-index"},{"next_command",{{"index_mutation",true},{"argv",Json::array({"shin-context","build"})}}}},
        {{"code","another-mutating-action"},{"next_command",{{"index_mutation",true}}}},
        {{"code","inspect-impact"},{"next_command",{{"index_mutation",false},{"argv",Json::array({"shin-context","impact"})}}}}
    })}};
    const auto readonly_action = session.at("next_actions").at(2);
    local_session_actions(session);
    auto request = local_rpc::reply("query-wait");
    request.update({{"command","query"},{"root","/fixture"},{"query","needle"},{"path",""},{"record",""},{"snapshot",""}});
    auto lookup = request;
    const Json key = {{"protocol","http"},{"role","client"},{"name","/parcels"},{"method","GET"}};
    lookup.update({{"command","inspect"},{"query",""},{"snapshot","fnv1a64:0123456789abcdef"},
                   {"analysis",{{"view","contract-lookup"},{"keys",Json::array({key})}}}});
    local_rpc::validate_request(lookup);
    auto scoped = lookup;
    scoped["path"] = "schema.yaml";
    scoped["analysis"]["view"] = "contracts";
    local_rpc::validate_request(scoped);
    auto seed = scoped;
    seed["analysis"] = {{"view","contracts"},{"distinct_first",true}};
    local_rpc::validate_request(seed);
    for (const auto& flag : {Json(1), Json(false), Json("true")}) {
        auto invalid = seed;
        invalid["analysis"]["distinct_first"] = flag;
        refused("invalid-inspect-view", [&] { local_rpc::validate_request(invalid); });
    }
    seed["analysis"]["keys"] = Json::array({key});
    refused("invalid-inspect-view", [&] { local_rpc::validate_request(seed); });
    for (const auto& keys : {Json::array(), Json::array({Json{{"name","/items"}}}), Json(9, key)}) {
        auto invalid = scoped;
        invalid["analysis"]["keys"] = keys;
        refused("invalid-inspect-view", [&] { local_rpc::validate_request(invalid); });
    }
    for (const auto& change : Json::array({
            {{"command","query"}}, {{"snapshot",""}}, {{"path","direct.ts"}}, {{"record","r"}},
            {{"query","other"}}, {{"symbol","other"}}, {{"cursor","next"}}
        })) {
        auto invalid = lookup;
        invalid.update(change);
        refused("service-request-invalid", [&] { local_rpc::validate_request(invalid); });
    }
    for (const auto& change : Json::array({
            {{"role","producer"}}, {{"protocol","unknown"}}, {{"method","EXEC"}}, {{"name","a OR b"}},
            {{"name",true}}, {{"name",std::string(241,'x')}}, {{"path","other.ts"}}
        })) {
        auto invalid = lookup;
        invalid["analysis"]["keys"][0].update(change);
        refused("service-request-invalid", [&] { local_rpc::validate_request(invalid); });
        invalid = scoped;
        invalid["analysis"]["keys"][0].update(change);
        refused("invalid-inspect-view", [&] { local_rpc::validate_request(invalid); });
    }
    auto forged = request;
    forged["live_qualification"] = std::string(64, 'a');
    refused("service-request-invalid", [&] { local_rpc::validate_request(forged); });
    for (const auto budget : {5000, 20000}) {
        request["readiness_wait_ms"] = budget;
        local_rpc::validate_request(request);
    }
    for (const auto& budget : Json::array({4999,20001,-1,true,20000.0,"20000",nullptr})) {
        request["readiness_wait_ms"] = budget;
        refused("service-request-invalid", [&] { local_rpc::validate_request(request); });
    }
    request["readiness_wait_ms"] = 20000; request["command"] = "status";
    refused("service-request-invalid", [&] { local_rpc::validate_request(request); });
    for (const auto i : {0,1}) {
        check(session.at("next_actions").at(i).at("code") == "wait-for-background-qualification");
        check(!session.at("next_actions").at(i).contains("next_command"));
        check(session.at("next_actions").at(i).at("automatic_execution") == false);
    }
    check(session.at("next_actions").at(2) == readonly_action && session.at("review_required") == true);
    auto success = local_rpc::reply("id"); success.update({{"ok", true}, {"result", {{"ok", true}}}});
    check(local_rpc::project_response(success, "id").at("ok") == true);
    auto owned = success;
    owned["result"]["source_context"] = std::string(8192, 's');
    const auto payload = local_rpc::project_response(std::move(owned), "id");
    check(payload.at("source_context") == std::string(8192, 's'));
    auto inconsistent = success;
    inconsistent["result"]["ok"] = false;
    refused("service-response-invalid", [&] { local_rpc::project_response(std::move(inconsistent), "id"); });
    auto missing = success;
    missing.erase("result");
    refused("service-response-invalid", [&] { local_rpc::project_response(std::move(missing), "id"); });
    auto mismatch = local_rpc::failure("id", "service-version-mismatch", "test");
    mismatch["observer_version"] = "2.0.5-dev.999";
    refused("service-version-mismatch", [&] { local_rpc::project_response(mismatch, "id"); });
    refused("service-response-invalid", [&] { local_rpc::control_response(mismatch, "id", SHIN_OBSERVER_VERSION); });
    refused("service-response-invalid", [&] { local_rpc::project_response(mismatch, "wrong"); });
    for (const auto& change : Json::array({
            {{"ok", true}}, {{"result", {{"ok", true}}}}, {{"request_id", 5}},
            {{"observer_version", Json::array()}}, {{"schema_version", "other"}},
            {{"error", {{"code", "service-version-mismatch"}, {"message", 5}}}},
            {{"error", {{"code", "service-unavailable"}, {"message", "test"}}}}})) {
        auto value = mismatch; value.update(change);
        refused("service-response-invalid", [&] { local_rpc::project_response(value, "id"); });
    }
    success["observer_version"] = "2.0.5-dev.999";
    refused("service-response-invalid", [&] { local_rpc::project_response(success, "id"); });
    success["observer_version"] = SHIN_OBSERVER_VERSION;
    success["core_version"] = "2.0.5-dev.999";
    refused("service-response-invalid", [&] { local_rpc::project_response(success, "id"); });
    request["command"] = "query";
    request["core_version"] = "2.0.5-dev.999";
    refused("service-version-mismatch", [&] { local_rpc::validate_request(request); });
    auto same_version = local_rpc::failure("id", "service-busy", "test");
    refused("service-busy", [&] { local_rpc::project_response(same_version, "id"); });
    const Json backlog{{"schema_version", "shin.local-transport-admission.v1"},
        {"reason", "connection-backlog"}, {"execution_started", false}};
    check(bounded_failure_diagnostic(backlog) == backlog);
    for (const auto& change : Json::array({{{"reason", "unknown"}}, {{"execution_started", true}},
        {{"extra", "arbitrary"}}, {{"execution_started", "false"}}})) {
        auto unsafe = backlog; unsafe.update(change);
        check(bounded_failure_diagnostic(unsafe).is_null());
    }
    std::cout << "mismatch diagnostics preserve response identity and installer version fences\n";
    return 0;
} catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
