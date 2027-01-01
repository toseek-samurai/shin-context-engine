#include "source_relations.h"

#include <array>
#include <charconv>
#include <tuple>
#include <re2/re2.h>

namespace shin::context {
namespace {
constexpr unsigned kMaxHops = 3;
using Identity = std::tuple<std::string_view, std::string_view, int>;

struct Chain {
    std::array<const GraphLink*, kMaxHops> steps{};
    unsigned depth = 0;
};

Json example(const Chain& chain) {
    Json steps = Json::array();
    for (unsigned i = 0; i < chain.depth; ++i) {
        const auto& edge = *chain.steps[i];
        steps.push_back({{"path", edge.path}, {"symbol", edge.source_symbol},
                         {"declaration_line", edge.source_start_line}, {"use_line", edge.line},
                         {"kind", edge.kind}});
    }
    return steps;
}
} // namespace

// Follow consumers outwards. A lexical owner and its declaration line
// must match the next edge's actual target. An import, callback value or
// an unrelated function in the same file never establishes another hop.
Json symbol_chains(const SourceGraph& graph, const std::string& path, const std::string& symbol,
                   unsigned depth_limit, std::size_t& remaining, int declaration_line, bool include_test_witnesses) {
    depth_limit = std::min(depth_limit, kMaxHops);
    const auto initial_budget = remaining;
    std::vector<Chain> queue(1);
    std::set<Identity> visited;
    std::array<std::size_t, kMaxHops> counts{};
    std::array<Json, kMaxHops> examples;
    Json test_witnesses = Json::array();
    std::set<Identity> test_owners;
    bool limited = false;
    for (std::size_t i = 0; i < queue.size() && !limited; ++i) {
        const Chain chain = queue[i];
        if (chain.depth >= depth_limit) continue;
        const auto* last = chain.depth ? chain.steps[chain.depth - 1] : nullptr;
        const auto& file = last ? last->path : path;
        const auto& target = last ? last->source_symbol : symbol;
        const auto line = last ? last->source_start_line : declaration_line;
        const auto& callers = graph.named_callers;
        const auto key = std::tie(target, file);
        auto it = std::lower_bound(callers.begin(), callers.end(), key, [&](auto id, const auto& wanted) {
            const auto& row = graph.links[id];
            return std::tie(row.target, row.resolved_path) < wanted;
        });
        for (; it != callers.end(); ++it) {
            const auto& edge = graph.links[*it];
            if (edge.resolved_path != file || edge.target != target) break;
            if (!remaining) { limited = true; break; }
            --remaining;
            if (line && edge.target_start_line != line) continue;
            if (edge.path == path && edge.source_symbol == symbol &&
                (!declaration_line || edge.source_start_line == declaration_line)) continue;
            Chain next = chain;
            next.steps[next.depth++] = &edge;
            if (include_test_witnesses && edge.kind == "source-call" && test_witnesses.size() < 3 &&
                test_or_example(edge.path) &&
                std::all_of(next.steps.begin(), next.steps.begin() + next.depth,
                            [](const auto* link) { return link->kind == "source-call"; }) &&
                test_owners.emplace(edge.path, edge.source_symbol, edge.source_start_line).second) {
                auto steps = example(next);
                if (steps.dump().size() <= 600) test_witnesses.push_back(std::move(steps));
            }
            if (!visited.emplace(edge.path, edge.source_symbol, edge.source_start_line).second) continue;
            ++counts[chain.depth];
            if (next.depth < depth_limit) queue.push_back(next);
            // One short witness at each indirect depth. Long paths still
            // count but never crowd the next pageable direct site out.
            if (next.depth > 1 && examples[chain.depth].is_null()) {
                auto steps = example(next);
                if (steps.dump().size() <= 600) examples[chain.depth] = std::move(steps);
            }
        }
    }
    Json witnesses = Json::array(), by_depth = Json::array();
    for (unsigned i = 0; i < depth_limit; ++i) {
        by_depth.push_back(counts[i]);
        if (!examples[i].is_null()) witnesses.push_back(std::move(examples[i]));
    }
    Json result = {{"scope", "static-named-callers"}, {"runtime_reachability_proven", false},
            {"max_hops", depth_limit}, {"edges_examined", initial_budget - remaining}, {"budget_exhausted", limited},
            {"distinct_owners_by_hop", std::move(by_depth)}, {"examples", std::move(witnesses)}};
    // Reaching a boundary says nothing about the presence of another caller.
    // Keep it distinct from running out of edge probes during a hop.
    if (depth_limit && counts[depth_limit - 1]) result["depth_reached"] = true;
    if (!test_witnesses.empty())
        result["test_or_example_witnesses"] = {{"execution", "not-run"}, {"examples", std::move(test_witnesses)}};
    return result;
}

std::optional<CallPathRequest> call_path_request(std::string_view question) {
    if (question.size() > 512) return std::nullopt;
    static const std::string endpoint =
        R"(((?:::)?[a-z_$][a-z0-9_$]*(?:(?:::|\.)[a-z_$][a-z0-9_$]*)*)(?:\s+in\s+([a-z0-9_@+./-]+?)(?::([1-9][0-9]{0,6}))?)?)";
    static const re2::RE2 syntax(
        R"((?i)\s*(?:trace(?: the)?(?: call path)?(?: from)?|how does|call path from)\s+)" +
        endpoint + R"(\s+(?:reach|to|call)\s+)" + endpoint + R"([?.]?\s*)");
    CallPathRequest request;
    std::string from_line, to_line;
    if (!re2::RE2::FullMatch(question, syntax, &request.from.symbol, &request.from.path, &from_line,
                            &request.to.symbol, &request.to.path, &to_line)) return std::nullopt;
    const auto validate = [](CallEndpoint& target, const std::string& line) {
        if (target.symbol.size() > 128 || target.path.size() > 256 || target.path.starts_with('/') ||
            target.path == "." || target.path == ".." || target.path.ends_with('/') ||
            target.path.starts_with("../") || target.path.find("/../") != target.path.npos ||
            target.path.ends_with("/..")) return false;
        if (target.path.starts_with("./")) target.path.erase(0, 2);
        if (!line.empty()) std::from_chars(line.data(), line.data() + line.size(), target.declaration_line);
        return target.declaration_line <= 1048576;
    };
    if (!validate(request.from, from_line) || !validate(request.to, to_line)) return std::nullopt;
    return request;
}

namespace {
struct Endpoints {
    std::array<Identity, 3> candidates{};
    std::size_t count = 0;
    std::uint32_t vertex = GraphLink::absent;
    bool limited = false;
    Json examples() const {
        Json result = Json::array();
        auto ordered = candidates;
        std::sort(ordered.begin(), ordered.begin() + count);
        for (const auto& [file, symbol, line] : std::span(ordered).first(count))
            if (file.size() <= 256)
                result.push_back({{"path", file}, {"symbol", symbol}, {"declaration_line", line}});
        return result;
    }
};

Endpoints resolve(const SourceGraph& graph, const CallEndpoint& endpoint, const CallQualifier& qualify) {
    auto name = std::string_view(endpoint.symbol);
    const auto separator = name.find_last_of(".:");
    if (separator != name.npos) name.remove_prefix(separator + 1);
    const bool qualified = separator != name.npos;
    Endpoints result;
    std::set<Identity> checked;
    unsigned probes = CallPath::max_probes;
    unsigned qualifier_probes = 8;
    for (const bool incoming : {false, true}) {
        const auto& ids = incoming ? graph.named_callers : graph.calls_by_owner;
        const Identity key{name, endpoint.path, endpoint.declaration_line};
        const auto address = [&](auto id) -> Identity {
            const auto& edge = graph.links[id];
            return incoming ? Identity{edge.target, edge.resolved_path, edge.target_start_line}
                            : Identity{edge.source_symbol, edge.path, edge.source_start_line};
        };
        auto it = std::lower_bound(ids.begin(), ids.end(), key, [&](auto id, const auto& wanted) { return address(id) < wanted; });
        while (it != ids.end()) {
            const auto address_key = address(*it);
            const auto [symbol, file, line] = address_key;
            if (symbol != name || (!endpoint.path.empty() && file != endpoint.path) ||
                (endpoint.declaration_line && line > endpoint.declaration_line)) break;
            if (probes == 0) { result.limited = true; return result; }
            --probes;
            const auto& edge = graph.links[*it++];
            if (edge.destination == GraphLink::absent) continue;
            if (it != ids.end() && address(*it) == address_key)
                it = std::upper_bound(it, ids.end(), address_key, [&](const auto& wanted, auto id) { return wanted < address(id); });
            if (qualified && checked.emplace(file, symbol, line).second) {
                if (qualifier_probes == 0 || !qualify) { result.limited = true; return result; }
                --qualifier_probes;
                const auto matches = qualify(endpoint, incoming ? edge.resolved_path : edge.path, line);
                if (!matches) { result.limited = true; continue; }
                if (!*matches) continue;
            } else if (qualified) continue;
            const Identity candidate{file, symbol, line};
            const auto used = std::span(result.candidates).first(result.count);
            if (std::find(used.begin(), used.end(), candidate) != used.end()) continue;
            result.vertex = incoming ? edge.destination : edge.owner;
            result.candidates[result.count++] = candidate;
            if (result.count == result.candidates.size()) return result;
        }
    }
    return result;
}
} // namespace

// Traverse by declaration identity. Entry points need not have incoming
// edges, and the terminal declaration need not have outgoing edges.
CallPath static_call_path(const SourceGraph& graph, const CallPathRequest& request, const CallQualifier& qualify) {
    const auto from = resolve(graph, request.from, qualify);
    const auto to = resolve(graph, request.to, qualify);
    if (from.count > 1 || to.count > 1) {
        CallPath path{"ambiguous", {}};
        if (from.count > 1) path.from_candidates = from.examples();
        if (to.count > 1) path.to_candidates = to.examples();
        path.candidates = from.count > 1 ? path.from_candidates : path.to_candidates;
        return path;
    }
    if (from.limited || to.limited) return {"limited", {}};
    if (!from.count || !to.count || from.vertex == to.vertex) return {"not-observed", {}};

    // The start plus at most one new vertex per charged probe. Keep scratch
    // independent of project size and confined to this request.
    using Id = std::uint32_t;
    struct Step { Id vertex, previous, edge, depth; };
    std::array<Step, CallPath::max_probes + 1> queue;
    std::array<Id, CallPath::max_probes * 2> seen{};
    const auto visit = [&](Id vertex) {
        auto slot = vertex % seen.size();
        while (seen[slot]) {
            if (seen[slot] == vertex + 1) return false;
            slot = (slot + 1) % seen.size();
        }
        seen[slot] = vertex + 1;
        return true;
    };
    visit(from.vertex);
    queue[0] = {from.vertex, 0, 0, 0};
    Id tail = 1;
    bool limited = false;
    unsigned remaining = CallPath::max_probes;
    for (Id pos = 0; pos < tail; ++pos) {
        const auto current = queue[pos];
        if (current.depth == CallPath::max_hops) { limited = true; continue; }
        const auto end = graph.call_offsets[current.vertex + 1];
        for (auto i = graph.call_offsets[current.vertex]; i < end; ++i) {
            if (!remaining) return {"limited", {}};
            --remaining;
            const auto id = graph.calls_by_owner[i];
            const auto& edge = graph.links[id];
            if (edge.destination == GraphLink::absent || !visit(edge.destination)) continue;
            if (edge.destination == to.vertex) {
                CallPath result{"observed", {&edge}};
                for (auto back = pos; back; back = queue[back].previous)
                    result.edges.push_back(&graph.links[queue[back].edge]);
                std::reverse(result.edges.begin(), result.edges.end());
                return result;
            }
            queue[tail++] = {edge.destination, pos, id, current.depth + 1};
        }
    }
    return {limited ? "limited" : "not-observed", {}};
}
} // namespace shin::context
