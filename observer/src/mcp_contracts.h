#pragma once

#include "shin/observer/observer.h"
#include "inspection_analysis.h"
#include <algorithm>
#include <set>
#include <tuple>
#include <vector>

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

// A direction describes the roles in the source, even when the request
// starts at a consumer or a handler. It never asserts runtime connectivity.
inline int contract_order(const Json& role) {
    if (role == "client" || role == "producer" || role == "use" || role == "reference") return 0;
    return role == "operation" ? 1 : 2;
}

// Group sites before considering any display limits. In particular, a
// second handler beyond the six shown pairs must prevent a unique route.
inline Json http_step(const Json& anchor, const char* role, const char* side, const Json& page) {
    const Json* only = nullptr;
    std::size_t sites = 0;
    bool different_method = false;
    std::set<std::string> methods;
    for (const auto& row : page.at("items")) {
        if (row.at("protocol") != "http" || row.at("role") != role || row.at("name") != anchor.at("name")) continue;
        if (row.at("method") != anchor.at("method") && row.at("method") != "?" && anchor.at("method") != "?") {
            different_method = true;
            continue;
        }
        ++sites;
        methods.insert(row.at("method").get<std::string>());
        only = &row;
    }
    if (!only) {
        if (page.contains("other_http_methods")) {
            for (const auto& entry : page.at("other_http_methods"))
                if (entry.at(0) == anchor.at("name") && entry.at(1) == role) different_method = true;
        }
        return {{"role", role}, {"state", different_method ? "different-method" : "not-observed"}};
    }
    if (sites > 1) {
        Json step{{"role", role}, {"state", "ambiguous"}, {"sites", sites}};
        if (methods.size() > 1) step["methods"] = methods;
        return step;
    }
    const bool weak = only->value("hint", false) || only->at("method") == "?";
    Json step{{"role", role}, {"state", weak ? "hint" : "observed"}, {"side", side},
              {"method", only->at("method")}, {"line", only->at("line")}};
    if (only->contains("path")) step["path"] = only->at("path");
    return step;
}

inline constexpr std::size_t contract_pair_limit = 6;

// Mixed files (e.g. an RSX query with both a URL and a resource ID)
// share one display allowance. Never duplicate paths from hidden pairs.
struct ContractSummaries {
    Json& report;
    std::size_t count = 0, bytes = 0;

    bool append(const char* field, Json summary) {
        if (!report.contains(field)) report[field] = Json::array();
        auto& list = report.at(field);
        const auto size = summary.dump().size() + (list.empty() ? 2 : 1);
        if (count >= contract_pair_limit || bytes + size > 6144) {
            report[std::string(field) + "_truncated"] = true;
            report["truncated"] = true;
            return false;
        }
        ++count;
        bytes += size;
        list.push_back(std::move(summary));
        return true;
    }
};

inline void add_http_routes(ContractSummaries& summaries, const Json& local, const Json& peer,
                            const Json* specification, bool limited) {
    std::set<std::tuple<std::string, std::string, std::string>> seen;
    for (const auto& anchor : local.at("items")) {
        if (anchor.at("protocol") != "http") continue;
        const auto& name = anchor.at("name").get_ref<const std::string&>();
        const auto& method = anchor.at("method").get_ref<const std::string&>();
        const auto& role = anchor.at("role").get_ref<const std::string&>();
        if (!seen.emplace(name, method, role).second) continue;
        Json steps = Json::array();
        bool ambiguous = false, weak = false, missing = false, conflict = false;
        std::string observed_method;
        for (const auto* kind : {"client", "operation", "handler"}) {
            const bool via = specification && std::string_view(kind) == "operation" && role != kind;
            const auto* side = role == kind ? "local" : via ? "openapi" : "peer";
            auto step = http_step(anchor, kind, side, role == kind ? local : via ? *specification : peer);
            // Keep the six-pair address limit. An extra candidate may
            // establish ambiguity, but cannot bypass the display budget.
            if (std::string_view(side) == "peer" && step.contains("line") && limited) {
                const auto& pairs = summaries.report.at("matches");
                const auto shown = [&](const Json& pair) {
                    return pair.at("protocol") == "http" && pair.at("name") == name &&
                        pair.at("local_role") == role && pair.at("local_method") == method &&
                        pair.at("peer_role") == kind && pair.at("peer_line") == step.at("line") &&
                        pair.at("peer_method") == step.at("method") &&
                        (!step.contains("path") || pair.at("peer_path") == step.at("path"));
                };
                if (std::none_of(pairs.begin(), pairs.end(), shown))
                    step = {{"role", kind}, {"state", "not-shown"}};
            }
            const auto& state = step.at("state");
            ambiguous |= state == "ambiguous";
            weak |= state == "hint";
            missing |= state == "not-observed" || state == "not-shown";
            conflict |= state == "different-method";
            if (step.contains("method") && step.at("method") != "?") {
                const auto& verb = step.at("method").get_ref<const std::string&>();
                if (!observed_method.empty() && observed_method != verb) conflict = true;
                observed_method = verb;
            }
            steps.push_back(std::move(step));
        }
        const auto* status = ambiguous ? "ambiguous" : conflict && !limited ? "method-conflict" : weak ? "hint" :
            missing || limited ? "incomplete" : "static-candidate";
        Json route{{"name", name}, {"method", method}, {"status", status}, {"steps", std::move(steps)}};
        if (!summaries.append("http_routes", std::move(route))) break;
    }
}

// The two sites in a pair borrow their verified pages. A many-to-many
// join has at most 16 * 16 pairs, but only the six shown need JSON.
struct ContractPair {
    const Json* local;
    const Json* peer;
    const char* basis;
    bool hint;
    bool first_flow;
    bool new_local = true, new_peer = true;

    Json evidence(bool lookup) const {
        const auto& a = *local;
        const auto& b = *peer;
        Json item{{"protocol", a.at("protocol")}, {"name", a.at("name")}, {"basis", basis}, {"hint", hint},
                  {"local_line", a.at("line")}, {"peer_line", b.at("line")},
                  {"local_role", a.at("role")}, {"peer_role", b.at("role")}};
        item["direction"] = contract_order(a.at("role")) < contract_order(b.at("role")) ?
            "local-to-peer" : "peer-to-local";
        if (lookup) item["peer_path"] = b.at("path");
        if (a.contains("scope")) item["local_scope"] = a.at("scope");
        if (b.contains("scope")) item["peer_scope"] = b.at("scope");
        if (a.contains("listener_line")) item["local_listener_line"] = a.at("listener_line");
        if (b.contains("listener_line")) item["peer_listener_line"] = b.at("listener_line");
        if (a.at("protocol") == "http") {
            item["local_method"] = a.at("method");
            item["peer_method"] = b.at("method");
        }
        return item;
    }
};

// Select from verified sites only. Prefer literal evidence, then cover
// distinct keys before spending another pair on the same channel. Within
// a channel, cover both ends before repeating either source location.
inline void select_contract_examples(std::vector<ContractPair>& pairs) {
    if (pairs.size() <= contract_pair_limit) {
        std::stable_partition(pairs.begin(), pairs.end(), [](const auto& p) { return !p.hint; });
        return;
    }
    const auto priority = [](const ContractPair& p) {
        return std::tuple{!p.hint, p.first_flow, int(p.new_local) + int(p.new_peer)};
    };
    for (auto slot = pairs.begin(); slot != pairs.begin() + contract_pair_limit; ++slot) {
        const auto best = std::max_element(slot, pairs.end(), [&](const auto& a, const auto& b) {
            return priority(a) < priority(b);
        });
        std::rotate(slot, best, best + 1);
        // HTTP keeps the existing route order and its three-step checks.
        if (slot->local->at("protocol") == "http") continue;
        for (auto it = slot + 1; it != pairs.end(); ++it) {
            if (it->local == slot->local) it->new_local = false;
            if (it->peer == slot->peer) it->new_peer = false;
        }
    }
    pairs.resize(contract_pair_limit);
}

// Count each side independently. Two senders and two listeners yield
// four pairs, but there are still only two observed listener sites.
struct ContractFlow {
    const Json* anchor;
    std::size_t local_sites = 0, peer_sites = 0;

    bool same_key(const Json& site) const {
        return anchor->at("protocol") == site.at("protocol") && anchor->at("name") == site.at("name") &&
               anchor->at("role") == site.at("role");
    }

    Json summary(const std::vector<ContractPair>& shown, bool limited) const {
        const auto& protocol = anchor->at("protocol");
        const char* source = protocol == "sql" ? "reference" : protocol == "retool" ? "use" : "producer";
        const char* target = protocol == "sql" ? "definition" : protocol == "retool" ? "resource" : "consumer";
        const bool forward = anchor->at("role") == source;
        const auto starts = forward ? local_sites : peer_sites;
        const auto ends = forward ? peer_sites : local_sites;
        const bool ambiguous = ends > 1 && (protocol == "sql" || protocol == "retool");
        Json numbers = Json::array();
        bool hint = false;
        for (std::size_t i = 0; i < shown.size(); ++i) {
            if (!same_key(*shown[i].local)) continue;
            numbers.push_back(i + 1);
            hint |= shown[i].hint;
        }
        const auto step = [&](const char* role, bool local, std::size_t sites, bool competing) {
            const char* state = !sites ? "not-observed" : competing ? "ambiguous" :
                !local && numbers.empty() ? "not-shown" : sites > 1 ? "multiple" : "observed";
            return Json{{"role", role}, {"side", local ? "local" : "peer"}, {"sites", sites}, {"state", state}};
        };
        const auto pairs = starts * ends;
        const char* status = ambiguous ? "ambiguous" : hint ? "hint" :
            limited || !pairs || numbers.size() < pairs ? "incomplete" : "static-candidate";
        return {{"protocol", protocol}, {"name", anchor->at("name")}, {"status", status},
                {"steps", Json::array({step(source, forward, starts, false), step(target, !forward, ends, ambiguous)})},
                {"observed_pairs", pairs}, {"match_numbers", std::move(numbers)}};
    }
};

// A join cannot widen any grant or create a resolved edge in a source graph.
inline Json compare_contracts(const Json& left, const Json& right, const std::string& project,
                              const std::string& snapshot, const std::string& path, bool keys_skipped,
                              const Json* specification = nullptr, Json binding = nullptr) {
    const auto& local = contract_page(left, "contracts");
    const auto& peer = contract_page(right, path.empty() ? "contract-lookup" : "contracts");
    Json report = {{"project", project}, {"snapshot", snapshot}, {"status", "compared"},
                   {"matches", Json::array()}, {"exhaustive", false}, {"runtime_verified", false},
                   {"local_remaining", local.at("remaining")}, {"peer_remaining", peer.at("remaining")},
                   {"peer_gaps", peer.at("gaps")}};
    if (path.empty()) {
        report["lookup"] = "indexed-contract-candidates";
        report["files_checked"] = peer.at("files_checked");
        report["keys_skipped"] = keys_skipped;
        report["candidates_truncated"] = peer.at("candidates_truncated");
    } else report["path"] = path;
    std::vector<ContractPair> pairs;
    std::vector<ContractFlow> flows;
    for (const auto& a : local.at("items")) {
        const auto& protocol = a.at("protocol");
        const auto& name = a.at("name").get_ref<const std::string&>();
        ContractFlow* flow = nullptr;
        if (protocol != "http") {
            if (protocol != "sql" && protocol != "retool" && protocol != "kafka" &&
                protocol != "jms" && protocol != "java-topic") continue;
            const auto found = std::find_if(flows.begin(), flows.end(), [&](const auto& f) { return f.same_key(a); });
            flow = found == flows.end() ? &flows.emplace_back(ContractFlow{&a}) : &*found;
            ++flow->local_sites;
        }
        for (const auto& b : peer.at("items")) {
            if (!shin::context::matching_contract_sites(a, b)) continue;
            bool hint = a.value("hint", false) || b.value("hint", false);
            const char* basis;
            if (protocol == "http") {
                const bool known = a.at("method") != "?" && b.at("method") != "?";
                basis = known ? "method-and-path" : "path-only";
                hint |= !known;
            } else if (protocol == "sql") {
                const bool unqualified = name.find('.') == name.npos;
                hint |= unqualified;
                basis = unqualified ? "unqualified-name" : "schema-and-object";
            } else if (protocol == "java-topic") {
                hint = true;
                basis = "java-topic-symbol";
            } else basis = protocol == "retool" ? "resource-id" : "destination-name";
            const bool first = flow && !flow->peer_sites;
            if (flow && flow->local_sites == 1) ++flow->peer_sites;
            pairs.push_back({&a, &b, basis, hint, first});
        }
    }
    const bool clipped = pairs.size() > contract_pair_limit;
    report["observed_pairs"] = pairs.size();
    select_contract_examples(pairs);
    for (const auto& pair : pairs) report.at("matches").push_back(pair.evidence(path.empty()));
    const bool partial = keys_skipped || peer.value("candidates_truncated", false) ||
        local.at("remaining") != 0 || peer.at("remaining") != 0;
    report["truncated"] = partial || clipped;
    const bool limited = partial || !local.at("gaps").empty() || !peer.at("gaps").empty();
    if (specification) {
        binding["remaining"] = specification->at("remaining");
        binding["gaps"] = specification->at("gaps");
        if (specification->at("remaining") != 0) report["truncated"] = true;
        report["openapi"] = std::move(binding);
    }
    ContractSummaries summaries{report};
    const bool http_limited = limited || clipped ||
        (specification && (specification->at("remaining") != 0 || !specification->at("gaps").empty()));
    // Reserve summaries for shown flows before unrelated, missing steps
    // in a mixed file consume the shared allowance.
    const auto shown = std::stable_partition(flows.begin(), flows.end(), [&](const auto& f) {
        return std::any_of(pairs.begin(), pairs.end(), [&](const auto& p) { return f.same_key(*p.local); });
    });
    for (auto it = flows.begin(); it != shown; ++it)
        if (!summaries.append("flows", it->summary(pairs, limited))) break;
    add_http_routes(summaries, local, peer, specification, http_limited);
    for (auto it = shown; it != flows.end(); ++it)
        if (!summaries.append("flows", it->summary(pairs, limited))) break;
    return report;
}
} // namespace shin::observer
