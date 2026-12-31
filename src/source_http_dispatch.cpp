#include "source_query_plan.h"
#include "source_relations.h"
#include <bit>
#include <re2/re2.h>

namespace shin::context {
bool SourceQueryPlan::seeks_http_dispatch(std::string_view question) const {
    // "Definition reads" describes a data operation. Never relax an actual
    // named definition, scoped path, caller, test or negative request.
    if (!passage_query || !preference.balance_code || !preference.declarations.empty() ||
        !preference.unbound_name.empty() || !preference.target_file.empty() || input.incoming_terms ||
        (input.intent != QuestionIntent::implementation && input.intent != QuestionIntent::definition) ||
        !passage_query->multi_operation(question)) return false;
    static const re2::RE2 web(R"((?i)\b(?:https?|rest|web|endpoints?)\b)");
    static const re2::RE2 handling(R"((?i)\b(?:dispatch(?:es|ed|ing)?|rout(?:e|es|ed|ing)|handl(?:e|es|ed|ing|ers?)|controllers?)\b)");
    static const re2::RE2 explicit_target(R"((?i)\b(?:definition of|declared|defined|implements|outbound|clients?)\b|\w\.\w|::)");
    return re2::RE2::PartialMatch(question, web) && re2::RE2::PartialMatch(question, handling) &&
           !re2::RE2::PartialMatch(question, explicit_target);
}

bool mapped_http_method(std::string_view header) {
    static const re2::RE2 mapping(
        R"((?m)^[ \t]*@(?:org\.springframework\.web\.bind\.annotation\.)?(?:Request|Get|Post|Put|Delete|Patch)Mapping\b)");
    return re2::RE2::PartialMatch(header, mapping);
}

// A file-level annotation nominates a path only. Look for two distinct
// collaborators under one method, optionally through one local call. All
// links must already be direct, resolved calls in this publication.
void SourceQueryPlan::select_http_dispatch(const SourceGraph& graph, const std::vector<std::string>& files) {
    const auto& words = *passage_query;
    const auto generic = words.word_bits("http https rest web request response controller handler service endpoint");
    const auto topics = [&](std::string_view name) { return words.word_bits(name) & ~generic; };
    using Method = std::pair<int, std::string_view>;
    struct Site { const GraphLink* call; std::uint64_t words; };
    struct MethodCalls {
        std::map<std::string_view, Site> peers;
        std::map<Method, const GraphLink*> local;
    };
    struct Match {
        const GraphLink* direct;
        const GraphLink* via;
        const GraphLink* next;
    };
    Match best{};
    int score = 0;
    bool tied = false;
    std::size_t left = 512;
    for (const auto& path : files) {
        const auto file = std::string_view(path).substr(path.rfind('/') + 1);
        const auto owner = topics(file.substr(0, file.rfind('.')));
        if (std::popcount(owner) < 2) continue;
        const auto edges = graph.outgoing.find(path);
        if (edges == graph.outgoing.end()) continue;
        if (edges->second.size() > left) return;
        left -= edges->second.size();
        std::map<Method, MethodCalls> calls;
        for (const auto index : edges->second) {
            const auto& edge = graph.links.at(index);
            if (edge.kind != "source-call" || edge.status != "resolved" || edge.source_symbol.empty() ||
                edge.source_start_line < 1 || edge.target_start_line < 1 ||
                edge.resolution.range_origin != "syntax-declaration") continue;
            auto& method = calls[{edge.source_start_line, edge.source_symbol}];
            if (edge.resolved_path == path) {
                method.local.try_emplace({edge.target_start_line, edge.target}, &edge);
            } else if (source_implementation_candidate(edge.resolved_path)) {
                const auto support = topics(edge.resolution.target_class);
                if (std::popcount(support) < 2) continue;
                // Keep the earliest supported call per distinct receiver.
                auto [it, fresh] = method.peers.try_emplace(edge.resolved_path, Site{&edge, support});
                if (!fresh && edge.line < it->second.call->line) it->second = {&edge, support};
            }
        }
        for (const auto& [key, entry] : calls) {
            for (const auto& [first_path, first] : entry.peers) {
                const auto consider = [&](const MethodCalls& group, const GraphLink* via) {
                    for (const auto& [other_path, other] : group.peers) {
                        if (!left) return false;
                        --left;
                        if (first_path == other_path || (!via && other_path < first_path) ||
                            !(first.words & ~other.words) || !(other.words & ~first.words)) continue;
                        const int strength = std::popcount(owner | first.words | other.words) + std::popcount(owner);
                        if (strength == score) tied = true;
                        if (strength <= score) continue;
                        score = strength;
                        tied = false;
                        best = {first.call, via, other.call};
                    }
                    return true;
                };
                if (!consider(entry, nullptr)) return;
                for (const auto& [helper, via] : entry.local) {
                    if (!left) return;
                    --left;
                    if (helper == key) continue;
                    const auto next = calls.find(helper);
                    if (next != calls.end() && !consider(next->second, via)) return;
                }
            }
        }
    }
    if (!best.direct || tied) return;
    const auto& entry = *best.direct;
    auto& targets = preference.declarations;
    targets.push_back({entry.path, entry.source_symbol, entry.source_start_line, entry.line, 0, 0, UsageKind::http_entry});
    const auto include = [&](const GraphLink& link) {
        targets.push_back({link.resolved_path, link.target, link.target_start_line, link.target_end_line,
                           0, 0, UsageKind::dispatch_step});
    };
    if (best.via) include(*best.via);
    include(entry);
    include(*best.next);
    preference.passages = nullptr;
    preference.terminology.reset();
    allow_call_example = false;
}
} // namespace shin::context
