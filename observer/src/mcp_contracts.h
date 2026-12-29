#pragma once

#include "shin/observer/observer.h"
#include "inspection_analysis.h"

namespace shin::observer {

inline const Json& contract_page(const Json& response, const char* view) {
    const auto& inventory = response.at("source_inventory");
    if (!inventory.value("live_source_verified", false) || !inventory.contains("analysis"))
        throw Error("source-inspection-unavailable", "A verified contract page is unavailable.");
    const auto& analysis = inventory.at("analysis");
    if (analysis.at("view") != view || analysis.at("offset") != 0 ||
        !analysis.at("items").is_array() || analysis.at("items").size() > 16)
        throw Error("source-inspection-unavailable", "Both contract pages must be verified.");
    return analysis;
}

// A join cannot widen either grant or create a resolved edge in a source graph.
inline Json compare_contracts(const Json& left, const Json& right, const std::string& project,
                              const std::string& snapshot, const std::string& path, bool keys_skipped) {
    const auto& local = contract_page(left, "contracts");
    const auto& peer = contract_page(right, path.empty() ? "contract-lookup" : "contracts");
    Json report = {{"project", project}, {"snapshot", snapshot},
                   {"matches", Json::array()}, {"exhaustive", false}, {"runtime_verified", false},
                   {"local_remaining", local.at("remaining")}, {"peer_remaining", peer.at("remaining")},
                   {"peer_gaps", peer.at("gaps")}};
    if (path.empty()) {
        report["lookup"] = "indexed-contract-candidates";
        report["files_checked"] = peer.at("files_checked");
        report["keys_skipped"] = keys_skipped;
        report["candidates_truncated"] = peer.at("candidates_truncated");
    } else report["path"] = path;
    auto& matches = report.at("matches");
    std::size_t observed = 0;
    for (const auto& a : local.at("items")) for (const auto& b : peer.at("items")) {
        const auto& protocol = a.at("protocol");
        const auto& name = a.at("name").get_ref<const std::string&>();
        if (!shin::context::matching_contract_sites(a, b)) continue;
        bool hint = a.value("hint", false) || b.value("hint", false);
        const char* basis;
        if (protocol == "http") {
            const bool known = a.at("method") != "?" && b.at("method") != "?";
            basis = known ? "method-and-path" : "path-only";
            hint |= !known;
        } else if (protocol == "sql") {
            hint = name.find('.') == name.npos;
            basis = hint ? "unqualified-name" : "schema-and-object";
        } else if (protocol == "retool") basis = "resource-id";
        else if (protocol == "kafka" || protocol == "jms") basis = "destination-name";
        else continue;
        ++observed;
        // A weak early match must not crowd out a later literal pair.
        if (matches.size() == 6 && (hint || !matches.back().at("hint").get<bool>())) continue;
        if (matches.size() == 6) matches.erase(matches.end() - 1);
        Json item{{"protocol", protocol}, {"name", name}, {"basis", basis}, {"hint", hint},
                  {"local_line", a.at("line")}, {"peer_line", b.at("line")},
                  {"local_role", a.at("role")}, {"peer_role", b.at("role")}};
        if (path.empty()) item["peer_path"] = b.at("path");
        if (a.contains("scope")) item["local_scope"] = a.at("scope");
        if (b.contains("scope")) item["peer_scope"] = b.at("scope");
        if (protocol == "http") {
            item["local_method"] = a.at("method");
            item["peer_method"] = b.at("method");
        }
        auto at = matches.end();
        if (!hint) while (at != matches.begin() && (at - 1)->at("hint") == true) --at;
        matches.insert(at, std::move(item));
    }
    report["observed_pairs"] = observed;
    report["truncated"] = keys_skipped || peer.value("candidates_truncated", false) || matches.size() < observed ||
                          local.at("remaining") != 0 || peer.at("remaining") != 0;
    return report;
}
} // namespace shin::observer
