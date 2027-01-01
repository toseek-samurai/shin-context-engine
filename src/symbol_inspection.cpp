#include "inspection_inputs.h"
#include "context_internal.h"
#include "source_relations.h"
#include "script_surface.h"

#include <tuple>

namespace shin::context {
namespace {
using Declaration = SyntaxDeclaration;
using Targets = std::vector<const Declaration*>;

Json location(const Declaration& decl) {
    Json result{{"name", decl.name}, {"kind", decl.kind}, {"line", decl.line},
                {"start_line", decl.start_line}, {"end_line", decl.end_line}};
    if (!decl.qualified_name.empty()) result["qualified_name"] = decl.qualified_name;
    return result;
}

// Preserve complete physical lines. Even when the signature does not fit,
// the original range remains usable with a narrower shin_read.
void excerpt(Json& row, const std::string& content, const std::vector<std::size_t>& offsets,
             int first, int last, std::size_t budget) {
    if (first < 1 || last < first || static_cast<std::size_t>(last) > offsets.size()) {
        row["text_status"] = "range-unavailable";
        return;
    }
    int shown = first - 1;
    while (shown < last) {
        const auto text = source_physical_view(content, offsets, first, shown + 1);
        if (text.size() > budget || Json(text).dump().size() > budget) break;
        ++shown;
    }
    if (shown >= first) {
        row["text"] = std::string(source_physical_view(content, offsets, first, shown));
        row["shown_end_line"] = shown;
    }
    row["text_status"] = shown == last ? "complete" : shown < first ? "line-too-long" : "prefix";
}

Targets select_targets(InspectionRows& rows, const SyntaxFacts& syntax, const Json& analysis,
                       const std::string& symbol, std::size_t lines) {
    Targets targets;
    if (!syntax.supported || !syntax.complete) {
        rows.gaps.insert(syntax.supported ? "incomplete-syntax" : "unsupported-syntax");
        // The C++ collector commits only after a complete walk with no
        // unknown syntax errors. Keep the gap visible even for a named
        // declaration whose independent call sites were recovered.
        if (symbol.empty() || syntax.language != "cpp" || syntax.cpp.empty()) return targets;
    }
    if (!symbol.empty()) {
        const int line = analysis.value("line", 0);
        for (const auto& decl : syntax.declarations)
            if ((decl.name == symbol || decl.qualified_name == symbol) && (!line || decl.line == line))
                targets.push_back(&decl);
        if (!syntax.complete && targets.size() == 1) {
            // A declaration containing the gap is absent from declarations
            // but can still be an overload. Require the independent walk to
            // identify the same free function uniquely.
            const auto& decl = *targets.front();
            bool confirmed = false;
            for (const auto& site : syntax.cpp) {
                if (site.name != decl.name || (site.kind != "definition" && site.kind != "static" &&
                    site.kind != "prototype" && site.kind != "static-prototype")) continue;
                if (symbol != decl.name && site.scope + site.name != symbol) continue;
                if (line && (line < site.line || line > site.end)) continue;
                if (confirmed || site.line != decl.start_line) {
                    rows.gaps.insert("ambiguous-declaration");
                    return {};
                }
                confirmed = true;
            }
            if (!confirmed) return {};
        }
        if (targets.size() != 1) {
            rows.gaps.insert(targets.empty() ? "no-matching-declaration" : "ambiguous-declaration");
            for (const auto* decl : targets) {
                auto item = location(*decl);
                item["role"] = "candidate";
                rows.add(std::move(item));
            }
            targets.clear();
        }
        return targets;
    }
    // The syntax tree nests methods within a class. A change confined to
    // a method must not inherit consumers of the entire class. Visit the
    // deepest matching declarations first, preserving siblings and headers.
    Targets ordered;
    for (const auto& decl : syntax.declarations) ordered.push_back(&decl);
    std::sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) {
        if (a->start_line != b->start_line) return a->start_line > b->start_line;
        return std::tie(a->end_line, a->name) < std::tie(b->end_line, b->name);
    });
    std::set<const Declaration*> seen;
    auto& ranges = rows.summary["changes"] = Json::array();
    for (const auto& range : analysis.at("changes")) {
        if (range.contains("deleted")) {
            ranges.push_back({{"status", "previous-snapshot-required"}});
            rows.gaps.insert("deleted-source");
            continue;
        }
        const int first = range.at("start_line"), last = range.at("end_line");
        if (static_cast<std::size_t>(last) > lines)
            throw_usage_error("invalid-inspect-view", "Changed lines must belong to the current source file.");
        std::size_t overlaps = 0;
        const Declaration* child = nullptr;
        for (const auto* candidate : ordered) {
            const auto& decl = *candidate;
            if (decl.start_line > last || decl.end_line < first) continue;
            const bool header = decl.line >= first && decl.line <= last;
            if (!header && child && child->end_line <= decl.end_line &&
                (decl.start_line < child->start_line || decl.end_line > child->end_line)) continue;
            child = candidate;
            ++overlaps;
            if (seen.insert(&decl).second) {
                if (targets.size() < 16) targets.push_back(&decl);
                else rows.gaps.insert("declaration-limit");
            }
        }
        if (!overlaps) rows.gaps.insert("unmapped-lines");
        ranges.push_back({{"start_line", first}, {"end_line", last}, {"overlapping_declarations", overlaps}});
    }
    std::sort(targets.begin(), targets.end(), [](const auto* a, const auto* b) {
        return std::tie(a->line, a->name) < std::tie(b->line, b->name);
    });
    return targets;
}

struct Sites {
    std::vector<const GraphLink*> callees, callers, tests, deferred;
    std::size_t local_member_calls = 0;
    bool incoming_deferred = false;
};

bool matches(const Declaration& decl, const std::string& name, int line) {
    return (line == decl.start_line || line == decl.line) &&
        (name == decl.name || (!decl.qualified_name.empty() && name == decl.qualified_name));
}

Sites select_sites(const SourceGraph& graph, const std::string& path, const Targets& targets,
                   bool context, InspectionRows& rows) {
    Sites sites;
    const auto collect = [&](const auto& edges, bool outgoing) {
        const auto found = edges.find(path);
        if (found == edges.end()) return;
        std::size_t work = 0;
        for (const auto id : found->second) {
            if (++work > 2048) { rows.gaps.insert("edge-work-limit"); break; }
            const auto& link = graph.links.at(id);
            if (link.status != "resolved" || link.target_start_line <= 0 || !named_source_relation_kind(link.kind))
                continue;
            const bool deferred = link.kind == "source-deferred-call";
            if (!outgoing && (link.kind == "source-call" || deferred) && link.path == path && !link.resolution.target_class.empty())
                ++sites.local_member_calls;
            const auto& name = outgoing ? link.source_symbol : link.target;
            const auto line = outgoing ? link.source_start_line : link.target_start_line;
            if (name.empty() || line <= 0) continue;
            const auto count = std::count_if(targets.begin(), targets.end(), [&](const auto* decl) {
                if (!matches(*decl, name, line)) return false;
                return outgoing || link.resolution.target_class.empty() || decl->qualified_name == link.resolution.target_class + "." + name;
            });
            if (count > 1) rows.gaps.insert("ambiguous-site");
            if (count != 1) continue;
            if (deferred) {
                if (!outgoing) sites.incoming_deferred = true;
                // A recursive callback can appear in both adjacency directions.
                if (!outgoing || link.path != link.resolved_path ||
                    std::find(sites.deferred.begin(), sites.deferred.end(), &link) == sites.deferred.end())
                    sites.deferred.push_back(&link);
                continue;
            }
            if (outgoing) sites.callees.push_back(&link);
            else if (test_or_example(link.path)) sites.tests.push_back(&link);
            else sites.callers.push_back(&link);
        }
    };
    collect(graph.incoming, false);
    if (context) collect(graph.outgoing, true);
    return sites;
}

Json site_row(const GraphLink& link, const char* role) {
    Json row = {{"role", role}, {"kind", link.kind}, {"source_path", link.path},
                {"source_line", link.line}, {"target_path", link.resolved_path},
                {"target_symbol", link.target}, {"target_start_line", link.target_start_line},
                {"target_end_line", link.target_end_line}};
    if (!link.resolution.target_class.empty()) row["target_class"] = link.resolution.target_class;
    if (link.resolution.call != CallResolution::direct)
        row["call_resolution"] = call_resolution_name(link.resolution.call);
    if (!link.source_symbol.empty()) {
        row["source_symbol"] = link.source_symbol;
        row["source_start_line"] = link.source_start_line;
    }
    return row;
}

// Read only the sites on this page. A reference is still useful when its
// text cannot be included. Never substitute a whole-file name match.
void add_previews(InspectionInputs& files, const std::string& path, const std::string& content,
                  const std::vector<std::size_t>& offsets, InspectionRows& rows) {
    std::map<std::string, std::pair<std::string, std::vector<std::size_t>>> cache;
    for (auto& item : rows.items) {
        if (!item.contains("source_path")) continue;
        const bool outgoing = item.at("role") == "outgoing";
        const auto file = item.at(outgoing ? "target_path" : "source_path").get<std::string>();
        const int line = item.at(outgoing ? "target_start_line" : "source_line");
        if (file == path) excerpt(item, content, offsets, line, line, 320);
        else {
            if (!cache.contains(file)) {
                if (cache.size() >= 3 || !files.available(file)) {
                    item["text_status"] = "locator-only";
                    continue;
                }
                auto& [text, starts] = cache[file];
                text = files.read(file);
                starts = source_line_offsets(text);
            }
            const auto& [text, starts] = cache.at(file);
            excerpt(item, text, starts, line, line, 320);
        }
    }
}
} // namespace

void inspect_symbols(const RuntimeOptions& options, InspectionInputs& files, const std::string& path,
                     const std::string& symbol, const Json& analysis, InspectionRows& rows) {
    const bool context = !symbol.empty();
    rows.summary["scope"] = context ? "exact-declaration-and-static-sites" : "current-lines-and-static-sites";
    rows.summary["runtime_coverage_proven"] = false;
    const auto content = files.read(path);
    const auto offsets = source_line_offsets(content);
    const auto syntax = inspection_declarations(content, path);
    const auto targets = select_targets(rows, syntax, analysis, symbol, offsets.size() -
        static_cast<std::size_t>(content.empty() || content.back() == '\n'));
    if (targets.empty()) return;
    const auto graph = reader_source_graph(options);
    const auto sites = select_sites(*graph, path, targets, context, rows);
    // The source is verified for this snapshot. Compare its bounded local
    // observations with the persisted graph, including after a cache hit.
    if (syntax.java_calls_limited ||
        (sites.local_member_calls < syntax.java_calls.size() && !rows.gaps.contains("edge-work-limit")))
        rows.gaps.insert("local-call-limit");
    if (graph->resolution_issues.contains(path)) rows.gaps.insert("unresolved-links-in-file");
    if (std::any_of(targets.begin(), targets.end(), [](const auto* decl) { return decl->kind == "method"; }))
        rows.gaps.insert("member-dispatch-not-exhaustive");
    rows.summary.update({{"declarations", targets.size()}, {"direct_sites", sites.callers.size() + sites.tests.size()},
                         {"test_or_example_sites", sites.tests.size()}});
    rows.summary["incoming_coverage"] = sites.callers.empty() && sites.tests.empty() && !sites.incoming_deferred
        ? "no-indexed-sites" : "observed-static-sites";
    if (context) rows.summary["outgoing_sites"] = sites.callees.size();
    if (!sites.deferred.empty()) rows.summary["deferred_sites"] = sites.deferred.size();
    for (const auto* decl : targets) {
        auto item = location(*decl);
        item["role"] = context ? "target" : "changed-declaration";
        if (context) excerpt(item, content, offsets, decl->start_line, decl->end_line, 1500);
        rows.add(std::move(item));
    }
    // Interleave buckets so a popular name does not displace all test sites.
    for (std::size_t i = 0; i < std::max({sites.callees.size(), sites.callers.size(), sites.tests.size(), sites.deferred.size()}); ++i) {
        if (i < sites.callees.size()) rows.add(site_row(*sites.callees[i], "outgoing"));
        if (i < sites.callers.size()) rows.add(site_row(*sites.callers[i], "direct"));
        if (i < sites.tests.size()) rows.add(site_row(*sites.tests[i], "test-or-example"));
        if (i < sites.deferred.size()) rows.add(site_row(*sites.deferred[i], "deferred"));
    }
    if (context) add_previews(files, path, content, offsets, rows);
    else {
        std::size_t remaining = 2048;
        for (const auto* decl : targets) {
            auto chains = symbol_chains(*graph, path, decl->name, 3, remaining, decl->start_line, true);
            if (chains.at("budget_exhausted") == true) rows.gaps.insert("chain-work-limit");
            if (chains.at("distinct_owners_by_hop")[1] == 0) continue;
            rows.add({{"role", "indirect"}, {"name", decl->name}, {"line", decl->line},
                      {"chains", std::move(chains)}});
        }
    }
}
} // namespace shin::context
