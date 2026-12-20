#include "source_implementation.h"
#include "context_internal.h"
#include "source_evidence.h"
#include "source_passage.h"
#include "source_query_terms.h"
#include "source_read.h"
#include "source_syntax.h"
#include "source_terminology.h"

#include <algorithm>
#include <bit>
#include <re2/re2.h>
#include <set>
#include <tuple>

namespace shin::context {
namespace {
constexpr std::size_t prefix_bytes = 4096;
constexpr std::size_t detail_bytes = 640;
constexpr std::size_t detail_lines = 24;

int description_support(const SourcePassageQuery& query, std::string_view text) {
    const auto exact = std::popcount(query.terms(text).exact);
    return exact >= 3 && static_cast<std::size_t>(2 * exact) >= query.concepts().size() ? exact : 0;
}

struct Window {
    std::size_t begin, end;
    bool intersects(Window other) const { return begin < other.end && other.begin < end; }
};

Window range(const Json& row) {
    return {row.at("byte_start").get<std::size_t>(), row.at("byte_end").get<std::size_t>()};
}

// All views borrow one already verified and masked source. The glossary is
// only a locator. Every emitted byte has a new, contiguous source binding.
struct Excerpts {
    const SourcePassageQuery& query;
    const Json& bodies;
    std::string_view text;
    const SourceRedaction& redaction;
    const std::vector<std::size_t>& offsets;
    const Json& lead;
    bool focused, secondary;
    const std::string& path = lead.at("path").get_ref<const std::string&>();
    Window selected = range(lead);

    std::size_t line(std::size_t at) const {
        return static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), at) - offsets.begin());
    }
    std::size_t stop(std::size_t n) const { return n < offsets.size() ? offsets[n] : text.size(); }
    bool occupied(Window span) const {
        return std::any_of(bodies.begin(), bodies.end(), [&](const Json& row) {
            return row.at("path") == path && span.intersects(range(row));
        });
    }
    std::optional<Json> excerpt(std::string_view name, std::size_t first, std::size_t last) const {
        if (!first || last < first || last > offsets.size()) return {};
        const auto start = offsets[first - 1], end = stop(last);
        if (end - start > 1024 || occupied({start, end}) || redaction.intersects(start, end)) return {};
        const auto bytes = text.substr(start, end - start);
        if (bytes.find_first_not_of(" \t\r\n") == bytes.npos) return {};
        return Json{{"path", path}, {"source_content_hash", lead.at("source_content_hash")},
                    {"span_hash", fnv1a64(bytes)}, {"byte_start", start}, {"byte_end", end},
                    {"start_line", first}, {"end_line", last}, {"target_symbol", name},
                    {"range_origin", "implementation-detail"}};
    }

    std::optional<Json> portion(std::size_t base, std::string_view name, const PythonLead& info, bool header) const {
        const auto at = base + (header ? info.header : info.statement);
        const auto finish = base + (header ? info.doc_begin : info.statement_end);
        const auto first = line(at);
        auto last = first - 1;
        while (last < offsets.size() && last < first + detail_lines - 1 && stop(last) < finish &&
               stop(last + 1) - offsets[first - 1] <= detail_bytes && !occupied({stop(last), stop(last + 1)}))
            ++last;
        if (stop(last) <= at || (header && stop(last) < base + info.name_end)) return {};
        return excerpt(name, first, last);
    }

    // Only text actually present in the selected excerpt can identify a
    // docstring. Never fill the gap between two noncontiguous excerpts.
    ImplementationDetails described(std::size_t base, std::string_view name, const PythonLead& info) const {
        if (!info.doc_end || !info.statement) return {};
        const auto left = std::max(selected.begin, base + info.doc_begin);
        const auto right = std::min(selected.end, base + info.doc_end);
        if (left >= right) return {};
        const auto description = text.substr(left, right - left);
        if (!query.matches_description(description)) return {};
        const bool strong = focused && description_support(query, description);
        if (secondary && !strong) return {};
        const bool header = !occupied({base + info.header, base + info.name_end});
        ImplementationDetails result{portion(base, name, info, header), {}};
        if (header && result.primary && strong) result.companion = portion(base, name, info, false);
        return result;
    }

    // Fast path for an opening quote in view. Only the immediately
    // enclosing declaration can own this literal.
    ImplementationDetails at_docstring(const SourceTerminology& glossary) const {
        const auto hit = text.substr(selected.begin, selected.end - selected.begin);
        for (std::size_t pos = 0; pos < hit.size();) {
            pos = hit.find_first_not_of(" \t\r\n", pos);
            if (pos == hit.npos) break;
            const auto marker = pos + (std::string_view("uUrR").find(hit[pos]) != hit.npos);
            if (marker < hit.size() && (hit[marker] == '\'' || hit[marker] == '"')) {
                const auto at = static_cast<int>(line(selected.begin + pos));
                const auto owners = glossary.overlapping(path, std::max(1, at - 24), at, true);
                if (owners.empty() || (owners.size() > 1 && owners[owners.size()-2].first == owners.back().first))
                    return {};
                const auto& owner = owners.back();
                const auto base = offsets.at(static_cast<std::size_t>(owner.first - 1));
                const auto info = python_lead(text.substr(base, prefix_bytes), owner.name, detail_bytes);
                if (base + info.doc_begin != selected.begin + pos) return {};
                return described(base, owner.name, info);
            }
            const auto next = hit.find('\n', pos);
            if (next == hit.npos) break;
            pos = next + 1;
        }
        return {};
    }

    // A single missing part must fit in full. Require a name and direct
    // evidence inside the intersection, or a corroborated Python description.
    std::optional<Json> completion(const SourceTerminology::Declaration& fact, Window span,
                                   const PythonLead& info) const {
        const auto owner = text.substr(span.begin, span.end - span.begin);
        if (owner.size() > prefix_bytes) return {};
        auto first = static_cast<std::size_t>(fact.start_line);
        auto last = static_cast<std::size_t>(fact.end_line);
        if (info.statement) first = line(span.begin + info.statement);
        const auto all = query.terms(owner);
        if (!all.anchored()) return {};
        const bool named = query.terms(fact.symbol_name).exact != 0;
        if (info.doc_end && query.matches_description(owner.substr(info.doc_begin, info.doc_end - info.doc_begin))) {
            const auto start = offsets[first - 1];
            if (!named && !query.terms(source_code_only(text.substr(start, span.end - start))).exact) return {};
        } else {
            const auto left = std::max(span.begin, selected.begin), right = std::min(span.end, selected.end);
            if (!named || 2u * std::popcount(all.exact) < query.concepts().size() ||
                !query.terms(text.substr(left, right - left)).exact) return {};
        }
        if (span.end > selected.end) {
            const auto start = offsets[first - 1];
            if (start < selected.begin || (start < selected.end && text[selected.end - 1] != '\n')) return {};
            first = std::max(first, lead.at("end_line").get<std::size_t>() + 1);
        } else {
            if (!selected.begin || text[selected.begin - 1] != '\n') return {};
            last = lead.at("start_line").get<std::size_t>() - 1;
        }
        return excerpt(fact.symbol_name, first, last);
    }
};

} // namespace

const GraphLink* asserted_implementation(const SourceGraph& graph, const Json& bodies, std::string_view query) {
    static const re2::RE2 explicit_request(R"rx((?i:\b(?:tests?|specs?|mocks?|fixtures?)\b)|[/"#_`])rx");
    if (re2::RE2::PartialMatch(query, explicit_request)) return nullptr;
    std::string question, name;
    const std::string* path = nullptr;
    int line = 0;
    for (const auto& body : bodies) {
        if (body.at("role") != "selected" || body.at("state") != "complete") continue;
        const auto& file = body.at("path").get_ref<const std::string&>();
        if (!test_source_path(file)) continue;
        const auto& text = body.at("text").get_ref<const std::string&>();
        std::string code;
        auto rest = std::string_view(text);
        while (const auto example = next_test_title(rest)) {
            if (example->text.size() < 12 || example->text.size() > 240) continue;
            if (question.empty()) question = to_lower(compact_whitespace(std::string(query)));
            const auto title = to_lower(compact_whitespace(std::string(example->text)));
            if (std::count(title.begin(), title.end(), ' ') < 2 || !mentions_identifier(question, title)) continue;
            if (code.empty()) code = source_code_only(text);
            const auto call = example->invocation;
            if (std::string_view(code).substr(call.data() - text.data(), call.size()) != call) continue;
            // A whole callback, exactly one asserted producer, and a unique
            // matching example. A bare setup call is never enough.
            const auto subject = test_subject(std::string_view(code).substr(text.size() - rest.size()),
                                              TestWindow::asserted);
            if (path || subject.name.empty()) return nullptr;
            path = &file;
            name = subject.name;
            line = body.at("start_line").get<int>() +
                   static_cast<int>(std::count(code.c_str(), subject.name.data(), '\n'));
        }
    }
    if (!path) return nullptr;
    const auto edges = graph.outgoing.find(*path);
    if (edges == graph.outgoing.end() || edges->second.size() > 512) return nullptr;
    const GraphLink* found = nullptr;
    for (const auto index : edges->second) {
        const auto& link = graph.links.at(index);
        if (link.line != line || link.target != name ||
            (link.kind != "source-call" && link.kind != "source-construct")) continue;
        if (link.status != "resolved" || link.target_range_origin != "syntax-declaration" ||
            link.target_start_line < 1 || link.target_end_line < link.target_start_line ||
            !source_implementation_candidate(link.resolved_path) || found) return nullptr;
        found = &link;
    }
    if (!found) return nullptr;
    for (const auto& body : bodies)
        if (body.at("path") == found->resolved_path && body.at("start_line") <= found->target_start_line &&
            body.at("end_line") >= found->target_start_line) return nullptr;
    return found;
}

std::optional<LocalFunction> LocalFunction::find(const SourceGraph& graph, const Json& bodies,
                                                  const SourcePreference& plan, std::string_view question) {
    if (plan.prefers_files() || plan.focus == SourceFocus::components) return {};
    std::optional<LocalFunction> best;
    std::pair<bool, int> strength{};
    bool tied = false;
    std::size_t remaining = 512;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto& row = bodies[i];
        const auto& path = row.at("path").get_ref<const std::string&>();
        if (row.at("state") != "complete" || !source_script_path(path) || !source_implementation_candidate(path) ||
            std::count_if(bodies.begin(), bodies.end(), [&](const auto& b) { return b.at("path") == path; }) != 1)
            continue;
        if (!plan.target_file.empty() && plan.target_file != path &&
            plan.target_file != std::string_view(path).substr(path.rfind('/') + 1)) continue;
        const auto edges = graph.outgoing.find(path);
        if (edges == graph.outgoing.end()) continue;
        if (edges->second.size() > remaining) return {};
        remaining -= edges->second.size();
        const auto first = row.at("start_line").get<int>(), last = row.at("end_line").get<int>();
        const auto& text = row.at("text").get_ref<const std::string&>();
        std::vector<std::size_t> lines;
        std::set<std::tuple<int, int, std::string_view>> checked;
        for (const auto id : edges->second) {
            const auto& edge = graph.links[id];
            if (edge.kind != "source-call" || edge.status != "resolved" || edge.resolved_path != path ||
                edge.target_range_origin != "syntax-declaration" || edge.target.empty() ||
                edge.target_start_line < 1 || edge.target_end_line < edge.target_start_line ||
                (edge.line >= edge.target_start_line && edge.line <= edge.target_end_line)) continue;
            const bool definition = first <= edge.target_start_line && edge.target_end_line <= last;
            const bool site = first <= edge.line && edge.line <= last;
            if (definition == site || !checked.emplace(edge.target_start_line, edge.target_end_line, edge.target).second)
                continue;
            // A call alone cannot nominate an unnamed helper. For a broad
            // question require support inside the declaration itself.
            const bool named = mentions_identifier(question, edge.target);
            int support = 0;
            if (!named) {
                if (!definition || !plan.passages) continue;
                if (lines.empty()) lines = source_line_offsets(text);
                const auto span = source_physical_view(text, lines, edge.target_start_line - first + 1,
                                                        edge.target_end_line - first + 1);
                support = std::popcount(plan.passages->word_bits(source_code_only(span)) &
                                        ~plan.passages->word_bits(edge.target));
                if (support < 3) continue;
            }
            const auto score = std::pair(named, support);
            if (score > strength) {
                strength = score;
                best = LocalFunction{&edge, i, definition};
                tied = false;
            } else if (score == strength && (best->selected != i || best->call->target != edge.target ||
                       best->call->target_start_line != edge.target_start_line ||
                       best->call->target_end_line != edge.target_end_line)) tied = true;
        }
    }
    return tied ? std::nullopt : best;
}

std::optional<Json> LocalFunction::complement(const RuntimeOptions& options, const Json& body,
        const std::string& masked, const SourceRedaction& redaction, const std::vector<std::size_t>& offsets) const {
    const auto& edge = *call;
    const auto probe = probe_generated_path(options, edge.path, 64);
    if (!probe.complete) return {};
    const FactRow* function = nullptr;
    for (const auto& fact : probe.facts) {
        if (fact.record_type != "ts-function" || fact.symbol_name != edge.target || fact.range_origin != "syntax" ||
            fact.status != "active" || fact.verification_level != "source-observed") continue;
        if (function || fact.start_line != edge.target_start_line || fact.end_line != edge.target_end_line) return {};
        function = &fact;
    }
    if (!function || edge.line < 1 || static_cast<std::size_t>(edge.line) > offsets.size() ||
        static_cast<std::size_t>(function->end_line) > offsets.size()) return {};
    const auto stop = [&](std::size_t n) { return n < offsets.size() ? offsets[n] : masked.size(); };
    const auto selected_span = range(body);
    const Window declaration{offsets[function->start_line - 1], stop(function->end_line)};
    if (declaration.end - declaration.begin > 1024 || redaction.intersects(declaration.begin, declaration.end)) return {};
    const auto code = source_physical_view(masked, offsets, function->start_line, function->end_line);
    if (fnv1a64(code) != function->span_hash)
        throw_index_error("source-read-span-mismatch", "Selected declaration does not match its source bytes.", false);
    if (!mentions_identifier(source_code_only(code), edge.target)) return {};
    const auto site = static_cast<std::size_t>(edge.line);
    const auto line = source_physical_view(masked, offsets, edge.line, edge.line);
    if (line.size() > detail_bytes || !mentions_identifier(source_code_only(line), edge.target)) return {};
    auto first = static_cast<std::size_t>(function->start_line), last = static_cast<std::size_t>(function->end_line);
    if (definition_shown) {
        if (declaration.begin < selected_span.begin || declaration.end > selected_span.end) return {};
        // Include the assignment before the call and its multiline arguments.
        first = last = site;
        while (first > 1 && site - first < 3 && stop(last) - offsets[first - 2] <= detail_bytes / 2 &&
               !selected_span.intersects({offsets[first - 2], stop(last)}) &&
               !redaction.intersects(offsets[first - 2], offsets[first - 1])) --first;
        while (last < offsets.size() && offsets[last] < masked.size() && last - first + 1 < detail_lines &&
               stop(last + 1) - offsets[first - 1] <= detail_bytes &&
               !selected_span.intersects({offsets[first - 1], stop(last + 1)}) &&
               !redaction.intersects(stop(last), stop(last + 1))) ++last;
    } else if (offsets[site - 1] < selected_span.begin || stop(site) > selected_span.end) return {};
    const auto begin = offsets[first - 1], end = stop(last);
    if (selected_span.intersects({begin, end}) || redaction.intersects(begin, end)) return {};
    return Json{{"path", edge.path}, {"source_content_hash", body.at("source_content_hash")},
        {"span_hash", fnv1a64(std::string_view(masked).substr(begin, end - begin))},
        {"byte_start", begin}, {"byte_end", end}, {"start_line", first}, {"end_line", last},
        {"range_origin", definition_shown ? "local-call-window" : "local-function-definition"},
        {"target_symbol", edge.target}};
}

ImplementationSearch::ImplementationSearch(const SourcePreference& plan, const Json& selected, std::size_t count)
    : preference(plan), bodies(selected) {
    if (!plan.passages || !plan.passages->concepts().active()) return;
    int best = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& row = bodies.at(i);
        const auto& path = row.at("path").get_ref<const std::string&>();
        if (!path.ends_with(".py") || row.at("state") != "complete" || !source_implementation_candidate(path))
            continue;
        const auto score = description_support(*plan.passages, row.at("text").get_ref<const std::string&>());
        if (score > best) { best = score; focus = i; }
        else if (score == best) focus.reset();
    }
}

ImplementationDetails ImplementationSearch::inspect(const RuntimeOptions& options, std::size_t index,
        std::string_view masked, const SourceRedaction& redaction, const std::vector<std::size_t>& offsets) {
    const auto& lead = bodies.at(index);
    if (!preference.passages || !preference.owner_index || lead.at("state") != "complete" ||
        (index && focus != index)) return {};
    const Excerpts file{*preference.passages, bodies, masked, redaction, offsets, lead, focus == index, index != 0};
    const auto& query = file.query;
    const bool python = file.path.ends_with(".py");
    if (python) {
        if (auto direct = file.at_docstring(*preference.owner_index); direct.primary) return direct;
    }
    if (!query.concepts().active() || !source_program_path(file.path) || !source_implementation_candidate(file.path))
        return {};
    const auto start = file.lead.at("start_line").get<int>(), last = file.lead.at("end_line").get<int>();
    if (!python) {
        const auto owners = preference.owner_index->overlapping(file.path, start, last, false);
        if (std::none_of(owners.begin(), owners.end(), [&](const auto& owner) {
                return (owner.first < start || owner.last > last) && query.terms(owner.name).exact;
            })) return {};
    }

    // A local interval stays bounded even for a file with thousands of facts.
    const auto earliest = file.selected.begin - std::min(file.selected.begin, prefix_bytes);
    const auto first = static_cast<int>(std::lower_bound(offsets.begin(), offsets.end(), earliest) - offsets.begin()) + 1;
    ImplementationDetails documented;
    std::optional<Json> completion;
    bool same_owner = false;
    for (const auto& fact : preference.owner_index->declarations(options, file.path, first, last, remaining_records)) {
        if (static_cast<std::size_t>(fact.end_line) > offsets.size()) continue;
        const Window span{offsets[fact.start_line - 1], file.stop(fact.end_line)};
        if (!span.intersects(file.selected) || (span.begin >= file.selected.begin && span.end <= file.selected.end) ||
            span.end - span.begin > (python ? 4 * prefix_bytes : prefix_bytes)) continue;
        if (!remaining_owners) return {};
        --remaining_owners;
        if (redaction.intersects(span.begin, span.end)) continue;
        const auto text = masked.substr(span.begin, span.end - span.begin);
        if (fnv1a64(text) != fact.span_hash)
            throw_index_error("source-read-span-mismatch", "Selected declaration does not match its source bytes.", false);
        if (!mentions_identifier(text, fact.symbol_name)) continue;
        PythonLead info;
        bool described_here = false;
        if (python) {
            info = python_lead(text.substr(0, prefix_bytes), fact.symbol_name, detail_bytes);
            if (!info.statement) continue;
            if (auto part = file.described(span.begin, fact.symbol_name, info); part.primary) {
                if (documented.primary) return {};
                documented = std::move(part);
                described_here = true;
            }
        }
        if (index) continue;
        if (auto part = file.completion(fact, span, info)) {
            if (completion) return {};
            completion = std::move(part);
            same_owner = described_here;
        }
    }
    if (!completion) return documented;
    // Nested functions can have the same spelling. Only two parts derived
    // from the very same verified syntax record may travel together.
    if (!file.focused || !same_owner || !documented.primary ||
        range(*completion).intersects(range(*documented.primary))) documented.primary.reset();
    return {std::move(completion), std::move(documented.primary)};
}
} // namespace shin::context
