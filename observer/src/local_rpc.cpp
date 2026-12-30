#include "shin/observer/local_rpc.h"
#include <set>
#include "shin/observer/local_project.h"
#include "local_sessions.h"
#include "source_read.h"
#include "inspection_analysis.h"
#include "local_graph_map.h"
#include <algorithm>

namespace shin::observer::local_rpc {
Json reply(const std::string& id) {
    return {{"schema_version", "shin.local-rpc.v1"}, {"request_id", id},
        {"observer_version", SHIN_OBSERVER_VERSION}, {"core_version", SHIN_VERSION}};
}

Json failure(const std::string& id, const std::string& code, const std::string& message, const Json& diagnostic) {
    auto value = reply(id);
    value["ok"] = false;
    value["error"] = error_json(Error(code, message, diagnostic));
    return value;
}

namespace {
Json response_for_version(Json& response, const std::string& id, const std::string& observer_version,
                          const std::string& core_version, bool diagnose_mismatch = false) {
    if (!response.is_object() || response.value("schema_version", Json()) != "shin.local-rpc.v1" ||
        response.value("request_id", Json()) != id || validation_identifier(response.value("observer_version", Json())).empty() ||
        validation_identifier(response.value("core_version", Json())).empty() || !response.contains("ok") || !response.at("ok").is_boolean())
        throw Error("service-response-invalid", "Local response identity/version is invalid.");
    const auto error = response.value("error", Json());
    const bool valid_error = error.is_object() && !response.at("ok").get<bool>() && !response.contains("result") &&
        !validation_identifier(error.value("code", Json())).empty() && error.value("message", Json()).is_string() &&
        error.at("message").get_ref<const std::string&>().size() <= 4096;
    if (response.at("observer_version") != observer_version || response.at("core_version") != core_version) {
        // Only an explicit refusal may cross the version fence. Success payloads
        // and installer control responses still require the exact verified kit.
        if (diagnose_mismatch && valid_error && error.at("code") == "service-version-mismatch")
            throw Error("service-version-mismatch", "Client Observer " + observer_version + ", Core " + core_version +
                "; service Observer " + response.at("observer_version").get<std::string>() + ", Core " +
                response.at("core_version").get<std::string>() + ". Reconnect the MCP client after updating the kit; verify both components use the current installation.");
        throw Error("service-response-invalid", "Local response identity/version is invalid.");
    }
    if (response.contains("error")) {
        if (!valid_error) throw Error("service-response-invalid", "Local error response is invalid.");
        throw Error(error.at("code"), error.at("message"), error.value("diagnostic", Json()));
    }
    const auto result = response.find("result");
    if (result == response.end() || !result->is_object() || !result->contains("ok") || result->at("ok") != response.at("ok"))
        throw Error("service-response-invalid", "Local response success is inconsistent.");
    return std::move(*result);
}

} // namespace
Json project_response(Json response, const std::string& id) {
    return response_for_version(response, id, SHIN_OBSERVER_VERSION, SHIN_VERSION, true);
}
Json mcp_response(Json response, const std::string& id, const VerifiedMcpRuntime& runtime) {
    return response_for_version(response,id,runtime.observer_version(),runtime.core_version(),true);
}
Json control_response(Json response, const std::string& id, const std::string& observer_version, const std::string& core_version) {
    if (validation_identifier(observer_version).empty() || validation_identifier(core_version).empty())
        throw Error("service-version-mismatch", "A verified kit version is required for installation control.");
    return response_for_version(response, id, observer_version, core_version);
}

std::string string_field(const Json& value, const char* key, std::size_t limit) {
    if (!value.contains(key) || !value.at(key).is_string())
        throw Error("service-request-invalid", "Required string field is missing.");
    const auto result = value.at(key).get<std::string>();
    if (result.size() > limit || result.find('\0') != std::string::npos)
        throw Error("service-request-invalid", "Request string exceeds its bounds.");
    return result;
}

void validate_request(const Json& value) {
    const std::set<std::string> allowed{"schema_version", "request_id", "observer_version", "core_version",
                                        "command", "root", "query", "path", "record", "snapshot"};
    const std::set<std::string> optional{"diagnostic", "session_id", "parent_request_id", "model_id", "wait_for_ready",
        "readiness_wait_ms", "session", "mcp_runtime", "status_projection", "range", "symbol", "cursor", "analysis"};
    if (!value.is_object())
        throw Error("service-request-invalid", "Unexpected local request fields.");
    for (const auto& key : allowed)
        if (!value.contains(key)) throw Error("service-request-invalid", "Required local request field is missing.");
    for (const auto& [key, entry] : value.items()) {
        (void)entry;
        if (!allowed.contains(key) && !optional.contains(key)) throw Error("service-request-invalid", "Unknown local request field.");
    }
    for (const auto* key : {"session_id", "parent_request_id"}) if (value.contains(key)) {
        const auto text = string_field(value, key, 64);
        if (text.size() != 64 || !std::all_of(text.begin(), text.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        })) throw Error("service-request-invalid", "Correlation must be an opaque digest.");
    }
    if (value.contains("model_id") && (!value.contains("session_id") ||
        !valid_reported_model(string_field(value, "model_id", 64))))
        throw Error("service-request-invalid", "A reported model requires a session and a bounded model identifier.");
    if (value.at("schema_version") != "shin.local-rpc.v1" || value.at("observer_version") != SHIN_OBSERVER_VERSION ||
        value.at("core_version") != SHIN_VERSION)
        throw Error("service-version-mismatch", "Restart the service with the same installed kit as its client.");
    if (string_field(value, "request_id", 96).empty())
        throw Error("service-request-invalid", "A request identity is required.");
    const auto command = string_field(value, "command", 32);
    if (value.contains("analysis") && graph_map_request(value.at("analysis"))) {
        if (command != "inspect" || !string_field(value, "path", 4096).empty() ||
            !string_field(value, "query", 4096).empty() || !string_field(value, "record", 1024).empty() ||
            string_field(value, "snapshot", 32).size() != 24 || value.contains("symbol") || value.contains("cursor") ||
            value.contains("mcp_runtime") || !value.contains("diagnostic") || value.at("diagnostic") != true)
            throw Error("service-request-invalid", "Project map requires a local diagnostic inspection and a snapshot.");
    } else if (value.contains("analysis") && shin::context::valid_contract_lookup(value.at("analysis"))) {
        if (command != "inspect" || !string_field(value, "path", 4096).empty() ||
            !string_field(value, "query", 4096).empty() || !string_field(value, "record", 1024).empty() ||
            string_field(value, "snapshot", 32).size() != 24 || value.contains("symbol") || value.contains("cursor"))
            throw Error("service-request-invalid", "Contract lookup requires just the peer snapshot and keys.");
    } else if (value.contains("symbol") || value.contains("cursor") || value.contains("analysis")) {
        if (command != "inspect" || string_field(value, "path", 4096).empty() ||
            !string_field(value, "record", 1024).empty() ||
            (value.contains("symbol") && string_field(value, "symbol", 128).empty()) ||
            (value.contains("cursor") && string_field(value, "cursor", 64).empty()))
            throw Error("service-request-invalid", "Symbol and cursor require a file inspection and nonempty values.");
        if (value.contains("analysis")) {
            try { shin::context::validate_inspection(value.at("analysis"), value.value("symbol", "")); }
            catch (const shin::context::CliError& e) { throw Error(e.code(), e.what()); }
        }
    }
    if (value.contains("range")) {
        if (command != "read" || !string_field(value, "record", 1024).empty() || string_field(value, "path", 4096).empty())
            throw Error("service-request-invalid", "A source range belongs to an explicit file read.");
        const auto& range = value.at("range");
        try {
            if (range.is_array()) {
                if (range.empty() || range.size() > 4 || !range.front().is_object() ||
                    range.front().value("path", Json()) != value.at("path"))
                    throw Error("service-request-invalid", "A fragment read requires one to four bound selectors.");
                for (const auto& item : range) {
                    if (!item.is_object() || item.size() != 4 || string_field(item, "path", 4096).empty() ||
                        string_field(item, "span_hash", 24).size() != 24 ||
                        string_field(item, "source_content_hash", 24).size() != 24 || !item.contains("range"))
                        throw Error("service-request-invalid", "Incomplete fragment locator.");
                    const auto bounds = shin::context::parse_source_read_range(item.at("range"));
                    if (bounds.unit != shin::context::SourceReadRange::Unit::byte || bounds.end - bounds.begin > 4096)
                        throw Error("service-request-invalid", "Use a bounded SOURCE byte range.");
                }
            } else (void)shin::context::parse_source_read_range(range);
        }
        catch (const shin::context::CliError& error) { throw Error(error.code(), error.what()); }
    }
    if (value.contains("status_projection") && (command != "service-status" ||
        (value.at("status_projection") != "retained-charts" && value.at("status_projection") != "project-charts")))
        throw Error("service-request-invalid", "The retained chart projection is available for service status only.");
    if (value.contains("mcp_runtime")) {
        const auto& runtime = value.at("mcp_runtime");
        if (!runtime.is_object() || runtime.size() != 2 || runtime.value("protocol",Json()) != "shin.mcp-service.v1" ||
            !runtime.contains("runtime_sha256") || !runtime.at("runtime_sha256").is_string() ||
            runtime.at("runtime_sha256").get_ref<const std::string&>().size() != 64 ||
            runtime.at("runtime_sha256").get_ref<const std::string&>().find_first_not_of("0123456789abcdef") != std::string::npos ||
            command == "service-status" || command == "service-stop")
            throw Error("service-request-invalid", "The MCP runtime identity is invalid or cannot control the service.");
    }
    if (value.contains("readiness_wait_ms") && (command != "query" ||
        !value.at("readiness_wait_ms").is_number_integer() || value.at("readiness_wait_ms") < kMinQueryReadinessMs ||
        value.at("readiness_wait_ms") > kMaxQueryReadinessMs))
        throw Error("service-request-invalid", "Query readiness waiting must be between 5000 and 20000 milliseconds.");
    if (value.contains("wait_for_ready") && (command != "status" || !value.at("wait_for_ready").is_boolean()))
        throw Error("service-request-invalid", "Readiness waiting is a boolean for project status only.");
    if (value.contains("diagnostic") && (!value.at("diagnostic").is_boolean() ||
        !std::set<std::string>{"query", "inspect", "read"}.contains(command)))
        throw Error("service-request-invalid", "Diagnostic labeling is a boolean for project reads only.");
    if (!std::set<std::string>{"status", "query", "inspect", "read", "checkpoint", "resume", "service-status", "service-stop"}.contains(command))
        throw Error("service-method-denied", "The local request surface is read-only except explicit service stop.");
    if (command == "checkpoint" || command == "resume") {
        LocalProjectRequest session; session.command = command; local_session_fields(value,session);
    } else if (value.contains("session")) throw Error("service-request-invalid","Task state belongs only to explicit session operations.");
    (void)string_field(value, "root", 4096);
    (void)string_field(value, "query", 4096);
    (void)string_field(value, "path", 4096);
    (void)string_field(value, "record", 1024);
    (void)string_field(value, "snapshot", 32);
}

}
