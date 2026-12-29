#include "source_evidence.h"
#include "source_query_plan.h"
#include "source_read.h"
#include "source_relations.h"
#include "context_internal.h"
#include <re2/re2.h>

namespace shin::context {
namespace {
struct Example {
    const GraphLink* first = nullptr;
    const GraphLink* second = nullptr;
    std::size_t index = 0;
};

// A question with extra constraints may not qualify for an inventory
// of callers. Use an explicitly named site in an already ranked file as
// an example only. Never infer a count, new file, or unobserved receiver.
Example call_example(const SourceGraph& graph, const Json& ranked, std::string_view question,
                     std::string_view name, std::string_view owner, std::string_view file) {
    Example choice;
    std::size_t remaining = CallPath::max_probes;
    const auto lower = to_lower(std::string(question));
    const bool same_file = lower.find("same-file") != lower.npos || lower.find("same file") != lower.npos;
    const bool tests = mentions_identifier(lower, "tests") || mentions_identifier(lower, "specs");
    const bool via_super = lower.find("through super") != lower.npos || lower.find("via super") != lower.npos;
    for (std::size_t i = 0; i < ranked.size(); ++i) {
        const auto& path = ranked[i].at("path").get_ref<const std::string&>();
        if (tests && !test_or_example(path)) continue;
        const auto filename = std::string_view(path).substr(path.rfind('/') + 1);
        const auto stem = filename.substr(0, filename.find('.'));
        if (stem.size() < 3 || !mentions_identifier(lower, to_lower(std::string(stem)))) continue;
        const auto at = graph.outgoing.find(path);
        if (at == graph.outgoing.end()) continue;
        if (at->second.size() > remaining) return {};
        remaining -= at->second.size();
        for (auto id : at->second) {
            const auto& link = graph.links[id];
            if (link.kind != "source-call" || link.status != "resolved" || link.target != name ||
                link.target_start_line <= 0 || link.resolution.range_origin != "syntax-declaration" ||
                (via_super && link.resolution.call != CallResolution::super_call) ||
                (!owner.empty() && link.resolution.target_class != owner) || (same_file && link.resolved_path != path)) continue;
            if (!file.empty() && file != link.resolved_path &&
                std::string_view(link.resolved_path).substr(link.resolved_path.rfind('/') + 1) != file) continue;
            if (!choice.first) choice = {&link, nullptr, i};
            else if (choice.first->resolved_path != link.resolved_path ||
                     choice.first->target_start_line != link.target_start_line) return {};
            else if (choice.first->path == path && choice.first->line != link.line && !choice.second)
                choice.second = &link;
        }
    }
    return choice;
}
} // namespace

void refine_call_examples(const SourceQueryPlan& plan, const SourceQueryPlan::Graph& graph,
                          std::string_view question, BoundSourceReader& reader, std::size_t max_bytes, Json& ranked) {
    if (ranked.empty() || question.size() > 512 || !plan.allow_call_example ||
        plan.input.operation || plan.input.workspace_configuration || plan.preference.prefers_files() ||
        plan.context_intent == QuestionIntent::callees || plan.context_intent == QuestionIntent::callback ||
        (plan.context_intent == QuestionIntent::direct_callers && !plan.preference.declarations.empty()) ||
        plan.context_intent == QuestionIntent::imports) return;
    static const re2::RE2 ask(
        R"((?i)^\s*(?:who|which|what)(?:\s+[\w$]+){0,6}?\s+(?:calls?|invokes?)\s+(?:the\s+)?(?:(?:private|public|protected|static|inherited)\s+)*(?:([a-z_$][\w$]*)\.)?([a-z_$][\w$]*)\b)");
    std::string_view owner, name;
    if (!re2::RE2::PartialMatch(question, ask, &owner, &name)) return;
    const auto choice = call_example(graph(), ranked, question, name, owner, plan.preference.target_file);
    if (!choice.first) return;
    const auto& path = choice.first->path;
    const auto hash = ranked[choice.index].at("source_content_hash").get<std::string>();
    const auto content = reader.read(path, hash, max_bytes);
    auto offsets = source_line_offsets(content);
    if (offsets.back() == content.size()) offsets.pop_back();
    Json examples = Json::array();
    for (auto site : {choice.first, choice.second}) {
        if (!site || site->line < 1 || static_cast<std::size_t>(site->line) > offsets.size()) break;
        const auto at = static_cast<std::size_t>(site->line - 1);
        if (!examples.empty() && examples.back().at("end_line") >= site->line) break;
        const auto after = [&](auto line) { return line < offsets.size() ? offsets[line] : content.size(); };
        auto first = at, last = at + 1;
        if (after(last) - offsets[first] > 1024) break;
        const auto floor = examples.empty() ? 0 : examples.back().at("end_line").get<std::size_t>();
        while (first > floor && first + 4 > at && after(last) - offsets[first - 1] <= 640) --first;
        while (last < offsets.size() && last < at + 6 && after(last + 1) - offsets[first] <= 768) ++last;
        const auto begin = offsets[first], end = after(last);
        const auto text = std::string_view(content).substr(begin, end - begin);
        examples.push_back({{"path", path}, {"source_content_hash", hash}, {"span_hash", fnv1a64(text)},
            {"start_line", first + 1}, {"end_line", last}, {"byte_start", begin}, {"byte_end", end},
            {"range_origin", "call-site-window"}});
    }
    if (examples.empty()) return;
    for (auto& row : ranked) {
        if (examples.size() == 8) break;
        const bool overlaps = row.at("path") == path &&
            std::any_of(examples.begin(), examples.end(), [&](const auto& item) {
                return item.at("range_origin") == "call-site-window" &&
                    row.at("byte_start") < item.at("byte_end") && item.at("byte_start") < row.at("byte_end");
            });
        if (!overlaps) examples.push_back(std::move(row));
    }
    ranked = std::move(examples);
}
} // namespace shin::context
