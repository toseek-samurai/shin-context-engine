#include "source_relations.h"

#include <array>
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
                   unsigned depth_limit, std::size_t& remaining, int declaration_line) {
    depth_limit = std::min(depth_limit, kMaxHops);
    const auto initial_budget = remaining;
    std::vector<Chain> queue(1);
    std::set<Identity> visited;
    std::array<std::size_t, kMaxHops> counts{};
    std::array<Json, kMaxHops> examples;
    bool limited = false;
    for (std::size_t i = 0; i < queue.size() && !limited; ++i) {
        const Chain chain = queue[i];
        if (chain.depth >= depth_limit) continue;
        const auto* last = chain.depth ? chain.steps[chain.depth - 1] : nullptr;
        const auto& file = last ? last->path : path;
        const auto& target = last ? last->source_symbol : symbol;
        const auto line = last ? last->source_start_line : declaration_line;
        const auto& callers = graph.named_callers;
        const auto key = std::tie(file, target);
        auto it = std::lower_bound(callers.begin(), callers.end(), key, [&](auto id, const auto& wanted) {
            const auto& row = graph.links[id];
            return std::tie(row.resolved_path, row.target) < wanted;
        });
        for (; it != callers.end(); ++it) {
            const auto& edge = graph.links[*it];
            if (edge.resolved_path != file || edge.target != target) break;
            if (!remaining) { limited = true; break; }
            --remaining;
            if (line && edge.target_start_line != line) continue;
            if ((edge.path == path && edge.source_symbol == symbol) ||
                !visited.emplace(edge.path, edge.source_symbol, edge.source_start_line).second) continue;
            Chain next = chain;
            next.steps[next.depth++] = &edge;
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
    return {{"scope", "static-named-callers"}, {"runtime_reachability_proven", false},
            {"max_hops", depth_limit}, {"edges_examined", initial_budget - remaining}, {"budget_exhausted", limited},
            {"distinct_owners_by_hop", std::move(by_depth)}, {"examples", std::move(witnesses)}};
}

// Resolve both endpoints in the observed call graph. Traverse by identity,
// never by a bare name or by all edges of a file. A caller need not be a
// callee, and a terminal declaration need not have outgoing edges.
CallPath static_call_path(const SourceGraph& graph, std::string_view question) {
    if (question.size() > 384) return {};
    static const re2::RE2 syntax(
        R"((?i)\s*(?:trace(?: the)?(?: call path)?(?: from)?|how does|call path from)\s+([a-z_$][a-z0-9_$]{0,127})\s+(?:reach|to|call)\s+([a-z_$][a-z0-9_$]{0,127})[?.]?\s*)");
    std::string from, to;
    if (!re2::RE2::FullMatch(question, syntax, &from, &to)) return {};
    std::set<Identity> starts, goals;
    const auto observe = [&](const std::string& path, const std::string& name, int line) {
        if (from == name && starts.size() < 4) starts.emplace(path, name, line);
        if (to == name && goals.size() < 4) goals.emplace(path, name, line);
    };
    for (auto id : graph.named_callers) {
        const auto& edge = graph.links[id];
        if (edge.kind != "source-call" || edge.status != "resolved" || edge.source_start_line < 1 ||
            edge.target_start_line < 1 || edge.target_range_origin != "syntax-declaration") continue;
        observe(edge.path, edge.source_symbol, edge.source_start_line);
        observe(edge.resolved_path, edge.target, edge.target_start_line);
    }
    if (starts.size() > 1 || goals.size() > 1) {
        CallPath path{"ambiguous", {}};
        for (const auto& [file, symbol, line] : starts.size() > 1 ? starts : goals)
            if (file.size() <= 256)
                path.candidates.push_back({{"path", file}, {"symbol", symbol}, {"declaration_line", line}});
        return path;
    }
    if (starts.empty() || goals.empty() || from == to) return {"not-observed", {}};
    const auto start = starts.begin(), goal = goals.begin();
    struct Step { Identity owner; std::size_t previous; const GraphLink* edge; unsigned depth; };
    std::vector<Step> queue{{*start, 0, nullptr, 0}};
    std::set<Identity> seen{*start};
    bool limited = false;
    unsigned remaining = CallPath::max_probes;
    for (std::size_t pos = 0; pos < queue.size(); ++pos) {
        const auto current = queue[pos];
        if (current.depth == CallPath::max_hops) { limited = true; continue; }
        const auto [path, name, line] = current.owner;
        const auto& ids = graph.calls_by_owner;
        auto it = std::lower_bound(ids.begin(), ids.end(), name,
            [&](auto id, auto key) { return graph.links[id].source_symbol < key; });
        for (; it != ids.end(); ++it) {
            const auto& edge = graph.links[*it];
            if (edge.source_symbol != name) break;
            if (!remaining) return {"limited", {}};
            --remaining;
            if (edge.path != path || edge.source_start_line != line || edge.kind != "source-call" ||
                edge.status != "resolved" || edge.target_start_line < 1 || edge.target_range_origin != "syntax-declaration")
                continue;
            Identity next{edge.resolved_path, edge.target, edge.target_start_line};
            if (!seen.insert(next).second) continue;
            if (next == *goal) {
                CallPath result{"observed", {&edge}};
                for (auto back = pos; back; back = queue[back].previous) result.edges.push_back(queue[back].edge);
                std::reverse(result.edges.begin(), result.edges.end());
                return result;
            }
            queue.push_back({next, pos, &edge, current.depth + 1});
        }
    }
    return {limited ? "limited" : "not-observed", {}};
}
} // namespace shin::context
