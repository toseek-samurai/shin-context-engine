#include "inspection_inputs.h"
#include "inspection_analysis.h"
#include "source_syntax.h"
#include "session_contract.h"
#include <algorithm>

namespace shin::context {
namespace {

constexpr std::size_t max_lookup_keys = 8;

bool valid_key(const Json& key) {
    if (!key.is_object() || !key.contains("name") || !key.at("name").is_string() ||
        !key.contains("protocol") || !key.contains("role")) return false;
    const auto& name = key.at("name").get_ref<const std::string&>();
    if (name.empty() || name.size() > 240 || name.find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-./{}$") != name.npos) return false;
    const auto& protocol = key.at("protocol");
    const auto& role = key.at("role");
    if (protocol == "http") {
        if (key.size() != 4 || !key.contains("method") || !name.starts_with('/') ||
            (role != "client" && role != "handler" && role != "operation")) return false;
        const auto& method = key.at("method");
        return method == "?" || method == "GET" || method == "POST" || method == "PUT" ||
               method == "DELETE" || method == "PATCH" || method == "HEAD" || method == "OPTIONS";
    }
    if (key.size() != 3) return false;
    if (protocol == "java-topic") {
        const auto last = name.rfind('.');
        return (role == "producer" || role == "consumer") && name.front() != '.' &&
            last != name.npos && last + 1 < name.size() && name.find('.') < last && name.find("..") == name.npos &&
            name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.$") == name.npos &&
            name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_", last + 1) == name.npos;
    }
    if (protocol == "sql") return role == "reference" || role == "definition";
    if (protocol == "retool") return role == "use" || role == "resource";
    return (protocol == "kafka" || protocol == "jms") && (role == "producer" || role == "consumer");
}

void http_site(const SyntaxDeclaration& site, InspectionRows& rows) {
    const auto split = site.name.find(" /");
    if (split == std::string::npos) return;
    const auto role = site.kind.starts_with("http-client") ? "client" :
                      site.kind.starts_with("http-handler") ? "handler" : "operation";
    const auto method = site.name.substr(0, split);
    rows.add({{"protocol", "http"}, {"role", role}, {"name", site.name.substr(split + 1)},
              {"method", method}, {"line", site.line}, {"hint", site.kind.ends_with("-hint") || method == "?"}});
}

void resource_descriptor(const std::string& content, InspectionRows& rows) {
    // Use the bounded, duplicate-rejecting JSON reader. The descriptor
    // belongs to the whole file, not to a guessed line in a nested object.
    try {
        const auto doc = parse_session_document(content);
        if (doc.is_object() && doc.contains("uuid") && doc.at("uuid").is_string()) {
            const auto& value = doc.at("uuid").get_ref<const std::string&>();
            if (!value.empty() && value.size() <= 160 && value.find_first_not_of(
                    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == value.npos) {
                rows.add({{"protocol", "retool"}, {"role", "resource"}, {"name", value},
                          {"line", 1}, {"scope", "file"}});
                return;
            }
        }
    } catch (const CliError&) {}
    rows.gaps.emplace("unverified-resource-id");
}

} // namespace

Json contract_lookup_request(const Json& items, bool& truncated) {
    Json keys = Json::array();
    for (const auto& site : items) {
        Json key{{"protocol", site.at("protocol")}, {"role", site.at("role")}, {"name", site.at("name")}};
        if (site.contains("method")) key["method"] = site.at("method");
        if (std::find(keys.begin(), keys.end(), key) != keys.end()) continue;
        if (!valid_key(key) || keys.size() == max_lookup_keys) truncated = true;
        else keys.push_back(std::move(key));
    }
    return {{"view", "contract-lookup"}, {"keys", std::move(keys)}};
}

bool valid_contract_keys(const Json& keys) {
    return keys.is_array() && keys.size() <= max_lookup_keys && std::all_of(keys.begin(), keys.end(), valid_key);
}

bool valid_contract_lookup(const Json& analysis) {
    if (!analysis.is_object() || analysis.size() != 2 || !analysis.contains("view") ||
        analysis.at("view") != "contract-lookup" || !analysis.contains("keys")) return false;
    return valid_contract_keys(analysis.at("keys"));
}

bool matching_contract_sites(const Json& a, const Json& b) {
    if (a.at("protocol") != b.at("protocol") || a.at("role") == b.at("role") ||
        a.at("name") == "" || a.at("name") != b.at("name")) return false;
    return a.at("protocol") != "http" || a.at("method") == "?" || b.at("method") == "?" ||
           a.at("method") == b.at("method");
}

bool contract_source_path(std::string_view path, const Json& keys) {
    for (const auto& key : keys) {
        const auto& protocol = key.at("protocol");
        if (protocol == "sql" && path.ends_with(".sql")) return true;
        if ((protocol == "kafka" || protocol == "jms" || protocol == "java-topic") && path.ends_with(".java")) return true;
        if (protocol == "http" && (path.ends_with(".java") || path.ends_with(".cs") || path.ends_with(".rsx") ||
            path.ends_with(".yml") || path.ends_with(".yaml") || source_script_path(path))) return true;
        if (protocol == "retool" && (path.ends_with(".rsx") || (path.starts_with("resources/") &&
            path.ends_with("/resource.json")) || path.ends_with(".yml") || path.ends_with(".yaml"))) return true;
    }
    return false;
}

void inspect_contracts(InspectionInputs& files, const std::string& path, InspectionRows& rows) {
    const auto content = files.read(path);
    rows.summary["runtime_verified"] = false;
    rows.summary["scope"] = "static-file-contracts";
    if (path.starts_with("resources/") && path.ends_with("/resource.json"))
        return resource_descriptor(content, rows);
    if (path.ends_with(".rsx")) return inspect_retool_contracts(path, content, rows);
    if (!source_script_path(path) && !path.ends_with(".java") && !path.ends_with(".cs") &&
        !path.ends_with(".sql") && !path.ends_with(".yaml") && !path.ends_with(".yml")) {
        rows.gaps.emplace("contract-language-unsupported");
        return;
    }
    const auto syntax = inspect_contract_syntax(content, path);
    if (!syntax.complete) {
        rows.gaps.emplace("incomplete-syntax");
        return;
    }
    if (syntax.unverified_kafka_listener) rows.gaps.emplace("unverified-kafka-listener");
    for (const auto& site : syntax.declarations) {
        const auto& kind = site.kind;
        if (kind.starts_with("http-")) http_site(site, rows);
        else if (kind == "table" || kind == "view")
            rows.add({{"protocol", "sql"}, {"role", "definition"}, {"name", site.name},
                      {"line", site.line}, {"object_type", kind}});
        else if (kind == "java-topic-consumer" || kind == "java-topic-producer" || kind == "kafka-container") {
            const bool symbolic = kind != "kafka-container";
            const bool producer = kind == "java-topic-producer";
            Json item{{"protocol", symbolic ? "java-topic" : "kafka"}, {"role", producer ? "producer" : "consumer"},
                      {"name", site.name}, {"line", site.line}, {"hint", symbolic}};
            if (!producer) item["listener_line"] = site.end_line;
            rows.add(std::move(item));
        } else if (kind.starts_with("kafka-") || kind.starts_with("jms-")) {
            const auto dash = kind.find('-');
            rows.add({{"protocol", kind.substr(0, dash)}, {"role", kind.substr(dash + 1)},
                      {"name", site.name}, {"line", site.line}});
        }
    }
    // Do not use the local SQL resolver's unqualified aliases as additional
    // definitions. A caller's search path is unknown in a different project.
    for (const auto& site : syntax.relations) {
        if (site.definition) continue;
        if (site.domain == SyntaxRelationDomain::sql_object)
            rows.add({{"protocol", "sql"}, {"role", "reference"}, {"name", site.name}, {"line", site.line}});
        if (site.domain == SyntaxRelationDomain::retool_workflow_block && site.kind == "source-resource-binding")
            rows.add({{"protocol", "retool"}, {"role", "use"}, {"name", site.name}, {"line", site.line}});
    }
    if (!rows.contract_keys && !rows.total) rows.gaps.emplace("no-static-contract-sites");
}

} // namespace shin::context
