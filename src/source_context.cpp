#include "source_context.h"
#include "context_internal.h"
#include "source_read.h"
#include "source_relations.h"
#include "source_query_terms.h"

namespace shin::context {
namespace {
constexpr std::size_t kContextBytes = 32 * 1024;
constexpr std::size_t kRelatedFileBytes = 4096;
constexpr std::size_t kRelatedBodies = 4;
constexpr std::size_t kDeclarationProbeRows = 64;
constexpr std::size_t kLinks = 16;
constexpr std::size_t kIncomingSites = 2;
constexpr std::size_t kSourceBytes = 4 * 1024 * 1024;

void require_context(bool condition) {
    if (!condition) throw CliError("source-context-binding", "source-context",
        "Source context could not preserve its bounded publication binding.", 1, false,
        "Use a current, complete source publication.");
}

// An import resolves a file. A shared identifier can select evidence inside it
// without asserting that the graph resolved a call to that declaration.
std::optional<FactRow> matching_declaration(const RuntimeOptions& options, const LinkRow& link,
                                            const Json& bodies, std::string_view query) {
    auto probe = probe_generated_path(options, link.resolved_path, kDeclarationProbeRows);
    if (!probe.complete) return std::nullopt;
    std::optional<FactRow> match;
    for (auto& fact : probe.facts) {
        if (fact.range_origin != "syntax" || !fact.source.starts_with("source-fact:") ||
            fact.span_hash.empty() || !mentions_identifier(query, fact.symbol_name)) continue;
        const bool mentioned = std::any_of(bodies.begin(), bodies.end(), [&](const Json& body) {
            return body.at("role") == "selected" && body.at("path") == link.path &&
                   body.at("start_line").get<int>() <= link.line && link.line <= body.at("end_line").get<int>() &&
                   mentions_identifier(body.at("text").get_ref<const std::string&>(), fact.symbol_name);
        });
        if (!mentioned) continue;
        // Export and declaration records can describe the same physical span.
        if (match && (match->start_line != fact.start_line || match->end_line != fact.end_line ||
                      match->symbol_name != fact.symbol_name || match->span_hash != fact.span_hash)) return std::nullopt;
        match = std::move(fact);
    }
    return match;
}
}

Json collect_source_context(const RuntimeOptions& options, const std::string& snapshot,
                            const Json& candidates, const std::map<std::string, std::string>& sources,
                            const std::optional<std::vector<std::string>>& incoming_terms, std::string_view query,
                            SourceContextScope scope, const SourceGraph* ranked_graph) {
    require_context(candidates.is_array() && candidates.size() <= 8);
    Json context = {{"policy", "selected-source-and-declared-target-ranges-v5"},
        {"answer_complete", false}, {"compiler_semantics", false}, {"readiness_assessed", false},
        {"relation_scope", incoming_terms ? "selected-ranges-and-incoming-declared-references"
                                          : "resolved-declared-links-only; ambiguous-and-unresolved-not-expanded"},
        {"bodies", Json::array()}, {"relations", Json::array()}, {"omissions", Json::array()},
        {"relation_inventories", Json::array()}, {"eligible_relations", 0},
        {"limits", {{"max_serialized_bytes", kContextBytes}, {"max_related_files", kRelatedBodies},
                    {"max_related_bodies", kRelatedBodies},
                    {"max_related_file_bytes", kRelatedFileBytes}, {"max_relations", kLinks},
                    {"max_materialization_source_bytes", kSourceBytes}}}};
    struct MaterializedSource {
        std::string text;
        SourceRedaction redaction;
    };
    std::map<std::string, MaterializedSource> contents;
    std::size_t source_bytes = 0;
    const auto read = [&](const std::string& path) -> const MaterializedSource& {
        require_context(sources.contains(path));
        auto found = contents.find(path);
        if (found == contents.end()) {
            require_context(contents.size() < 12);
            const auto file_budget = options.profile.source_fact_max_file_bytes > 0 ?
                std::min<std::size_t>(options.profile.source_fact_max_file_bytes, 2U * 1024U * 1024U) : 1024U * 1024U;
            auto content = read_bound_source(options.root, path, sources.at(path), file_budget);
            require_context(content.size() <= kSourceBytes - source_bytes);
            source_bytes += content.size();
            auto redaction = redact_source(content, path);
            found = contents.emplace(path, MaterializedSource{std::move(content), std::move(redaction)}).first;
        }
        return found->second;
    };
    const auto omit = [&](const std::string& path, const char* reason, const char* role) {
        context["omissions"].push_back({{"path", path}, {"reason", reason}, {"role", role}});
    };
    std::size_t serialized_bodies = 2; // array delimiters
    const auto append_body = [&](Json body, const std::string& text,
                                 const std::vector<std::size_t>& offsets, const char* role) {
        const auto& redaction = contents.at(body.at("path").get_ref<const std::string&>()).redaction;
        body["text"] = text;
        body["role"] = role;
        body["evidence_kind"] = "source-code";
        body["verification_level"] = "source-observed";
        redaction.annotate_body(body, offsets, body.at("byte_start"), body.at("byte_end"));
        // Reserve space for bounded metadata; never clip an evidence body.
        const auto bytes = body.dump().size() + !context["bodies"].empty();
        if (serialized_bodies + bytes > 16 * 1024) {
            omit(body.at("path"), "serialized-body-budget", role);
            // Keep the exact missing declaration address, not its rejected text.
            // Otherwise a bounded follow-up cannot distinguish targets in a file.
            for (const char* key : {"start_line", "end_line", "target_symbol"})
                if (body.contains(key)) context["omissions"].back()[key] = body.at(key);
            return;
        }
        serialized_bodies += bytes;
        context["bodies"].push_back(std::move(body));
    };
    std::vector<std::string> seeds;
    for (const auto& candidate : candidates) {
        const auto path = candidate.at("path").get<std::string>();
        const auto& content = read(path).text;
        const auto begin = candidate.at("byte_start").get<std::size_t>();
        const auto end = candidate.at("byte_end").get<std::size_t>();
        require_context(begin < end && end <= content.size() && end - begin <= 1024 &&
                        candidate.at("source_content_hash") == sources.at(path));
        const auto text = content.substr(begin, end - begin);
        const auto offsets = source_line_offsets(content);
        require_context(fnv1a64(text) == candidate.at("span_hash").get<std::string>() &&
            static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), begin) - offsets.begin()) ==
                candidate.at("start_line").get<std::size_t>() &&
            static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), end - 1) - offsets.begin()) ==
                candidate.at("end_line").get<std::size_t>());
        append_body(candidate, text, offsets, "selected");
        if (std::find(seeds.begin(), seeds.end(), path) == seeds.end()) seeds.push_back(path);
    }
    const bool selected_only = scope == SourceContextScope::selected;
    if (selected_only) {
        context["policy"] = "verified-selected-spans";
        context["relation_scope"] = "not-assessed";
    }
    // Reuse the resolved publication graph, but select range-owned edges before
    // applying delivery limits. A file-wide inspect preview can omit these edges.
    auto inspection = [&]() -> RetrievalSession {
        if (options.generated_snapshot)
            return RetrievalSession(options.generated_snapshot, RetrievalSessionOpenMode::verified_snapshot);
        return RetrievalSession(options, RetrievalSessionOpenMode::verified_snapshot);
    }();
    require_context(inspection.freshness().snapshot_id == snapshot);
    const auto local_graph = ranked_graph ? nullptr : reader_source_graph(options);
    const auto& graph = ranked_graph ? *ranked_graph : *local_graph;
    struct RelatedLink { const LinkRow* link; bool incoming; };
    std::vector<RelatedLink> retained;
    std::size_t incoming_count = 0;
    const bool function_values = incoming_terms && source_query_function_values(*incoming_terms);
    const auto names_target = [&](const LinkRow& link) {
        if (link.target_start_line <= 0) return false;
        const auto separator = link.target.find_last_of(".:");
        auto name = separator == std::string::npos ? link.target : link.target.substr(separator + 1);
        std::transform(name.begin(), name.end(), name.begin(), ascii_lower);
        return std::find(incoming_terms->begin(), incoming_terms->end(), name) != incoming_terms->end();
    };
    const auto select_relations = [&](const std::string& seed, bool incoming) {
        const auto& adjacency = incoming ? graph.incoming : graph.outgoing;
        const auto edges = adjacency.find(seed);
        if (edges == adjacency.end()) return;
        std::size_t total = 0, returned = 0;
        const auto owner = std::find_if(candidates.begin(), candidates.end(), [&](const Json& row) {
            return row.at("path") == seed && (row.contains("jsx_consumer_files") || row.contains("caller_files") ||
                                                 row.contains("function_value_files"));
        });
        const bool named_target = incoming && owner == candidates.end() && std::any_of(edges->second.begin(), edges->second.end(),
            [&](std::size_t index) { return names_target(graph.links.at(index)); });
        std::set<std::string_view> site_consumers;
        const auto select_edge = [&](std::size_t index) {
            const auto& link = graph.links.at(index);
            if (!source_relation_kind(link.kind)) return;
            if (!incoming && script_site_kind(link.kind) && (link.path == link.resolved_path ||
                ((function_reference_kind(link.kind) || link.kind == "source-construct") &&
                 !mentions_identifier(query, link.target)))) return;
            // Incoming references must point to a declaration. A name in the
            // question selects that declaration even if a neighboring source
            // range ranked above it.
            if (incoming && link.target_start_line <= 0) return;
            if (incoming && function_values && !function_reference_kind(link.kind)) return;
            if (incoming && owner != candidates.end() &&
                (owner->at("target_symbol") != link.target ||
                 (owner->value("cross_file_only", false) && link.path == seed) ||
                 (owner->contains("function_value_files") ? !function_reference_kind(link.kind) :
                  owner->contains("caller_files") ? link.kind != "source-call" : !jsx_usage_site(link)))) return;
            // An outgoing import already offers a named declaration probe.
            // Do not spend the body budget on every other call in a fragment.
            if (!incoming && link.kind == "source-call" && !mentions_identifier(query, link.target)) return;
            const int first = incoming ? link.target_start_line : link.line;
            const int last = incoming ? link.target_end_line : link.line;
            const bool selected_owner = named_target ? names_target(link) : std::any_of(candidates.begin(), candidates.end(), [&](const Json& c) {
                return c.at("path") == seed && c.at("start_line").get<int>() <= last &&
                       first <= c.at("end_line").get<int>();
            });
            if (!selected_owner) return;
            // An old import can locate a possible file, but cannot establish
            // a current edge. Only an independently verified, named declaration
            // from that file may join the selected excerpts.
            if (selected_only) {
                if (!incoming && link.kind == "source-import" && retained.size() < kLinks)
                    retained.push_back({&link, false});
                return;
            }
            ++total;
            context["eligible_relations"] = context.at("eligible_relations").get<std::size_t>() + 1;
            if (context["relations"].size() == kLinks || (incoming && incoming_count == kIncomingSites)) return;
            if (incoming && script_site_kind(link.kind) &&
                !site_consumers.insert(link.path).second) return;
            if (incoming) ++incoming_count;
            ++returned;
            context["relations"].push_back({{"direction", incoming ? "incoming" : "outgoing"},
                {"path", incoming ? link.path : link.resolved_path},
                {"source_path", link.path}, {"source_line", link.line}, {"target_path", link.resolved_path},
                {"kind", link.kind}, {"status", link.status}});
            if (!link.source_symbol.empty()) {
                context["relations"].back()["source_symbol"] = link.source_symbol;
                context["relations"].back()["source_start_line"] = link.source_start_line;
            }
            if (link.target_start_line > 0) {
                auto& edge = context["relations"].back();
                edge["target_start_line"] = link.target_start_line;
                edge["target_end_line"] = link.target_end_line;
                edge["target_range_origin"] = link.target_range_origin;
                edge["target_symbol"] = link.target;
            }
            retained.push_back({&link, incoming});
        };
        // Usage questions reserve their existing incoming budget for actual
        // call and JSX sites before filling it with other declared references.
        const auto is_site = [&](auto index) {
            const auto& kind = graph.links.at(index).kind;
            return script_site_kind(kind);
        };
        if (incoming) for (const auto index : edges->second)
            if (is_site(index)) select_edge(index);
        for (const auto index : edges->second) {
            if (!incoming || !is_site(index)) select_edge(index);
        }
        if (selected_only) return;
        context["relation_inventories"].push_back({{"path", seed},
            {"scope", incoming ? "incoming-declared-references" : "selected-source-ranges"},
            {"returned", returned}, {"total", total}, {"omitted", total - returned}, {"complete", total == returned}});
    };
    if (!selected_only && incoming_terms) for (const auto& seed : seeds) select_relations(seed, true);
    for (const auto& seed : seeds) select_relations(seed, false);
    // Keep existing payload delivery ahead of newly available declaration ranges.
    std::stable_partition(retained.begin() + static_cast<std::ptrdiff_t>(incoming_count), retained.end(),
                          [](const RelatedLink& related) { return related.link->target_start_line == 0; });
    std::set<std::tuple<std::string, int, int>> related;
    std::size_t attempted_related = 0;
    const auto selected_count = context["bodies"].size();
    for (const auto& [link, incoming] : retained) {
        const auto& path = incoming ? link->path : link->resolved_path;
        // The import probe requires one unambiguous identifier in the
        // question. A second path to the same file must not bypass it.
        if (!incoming && link->kind == "source-call" &&
            std::any_of(retained.begin(), retained.end(), [&](const RelatedLink& item) {
                return !item.incoming && item.link->kind == "source-import" &&
                       item.link->path == link->path && item.link->resolved_path == path;
            })) continue;
        int first = incoming ? link->line : link->target_start_line;
        int last = incoming ? link->line : link->target_end_line;
        if (!related.emplace(path, first, last).second) continue;
        std::optional<FactRow> declaration;
        const auto omit_related = [&](const char* reason) {
            omit(path, reason, selected_only ? "selected" : "related");
            if (first > 0) {
                auto& item = context["omissions"].back();
                item["start_line"] = first;
                item["end_line"] = last;
                item["target_symbol"] = declaration ? declaration->symbol_name : link->target;
            }
        };
        if (selected_only) {
            if (!sources.contains(path) || attempted_related == kRelatedBodies || query.empty()) continue;
            declaration = matching_declaration(options, *link, context.at("bodies"), query);
            if (!declaration) continue;
            first = declaration->start_line;
            last = declaration->end_line;
        }
        if (!sources.contains(path)) { omit_related("not-scanned-source"); continue; }
        if (attempted_related == kRelatedBodies && !contents.contains(path)) { omit_related("related-body-budget"); continue; }
        const auto& materialized = read(path);
        const auto& content = materialized.text;
        const auto offsets = source_line_offsets(content);
        if (!selected_only && !incoming_terms && first == 0 && link->kind == "source-import" &&
            content.size() > kRelatedFileBytes && !query.empty()) {
            declaration = matching_declaration(options, *link, context.at("bodies"), query);
            if (declaration) {
                first = declaration->start_line;
                last = declaration->end_line;
            }
        }
        const bool ranged = first > 0;
        const auto text = ranged ? source_physical_range(content, offsets, first, last) : content;
        const auto begin = ranged ? offsets.at(static_cast<std::size_t>(first - 1)) : 0;
        const auto end = begin + text.size();
        const bool covered = std::any_of(context["bodies"].begin(), context["bodies"].end(), [&](const Json& body) {
            return body.at("path") == path && body.at("byte_start").get<std::size_t>() <= begin &&
                   body.at("byte_end").get<std::size_t>() >= end;
        });
        // Keep a precise, typed call locator even when a ranked fragment
        // already contains the line along with unrelated source.
        if (covered && !(incoming && script_site_kind(link->kind))) continue;
        if (attempted_related == kRelatedBodies) { omit_related("related-body-budget"); continue; }
        ++attempted_related;
        if (materialized.redaction.intersects(begin, end) && trim(text).empty()) { omit_related("redacted"); continue; }
        if (text.size() > kRelatedFileBytes) { omit_related(ranged ? "related-range-too-large" : "related-file-too-large"); continue; }
        const auto end_line = ranged ? static_cast<std::size_t>(last) : content.empty() ? std::size_t{1} :
            static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), content.size() - 1) - offsets.begin());
        const auto span_hash = fnv1a64(text);
        if (declaration && span_hash != declaration->span_hash)
            throw_index_error("source-read-span-mismatch", "Selected span does not match its source bytes.", false);
        const auto origin = incoming ? "declared-reference-site" : ranged ? link->target_range_origin : "whole-related-file";
        Json body{{"path", path}, {"source_content_hash", sources.at(path)}, {"span_hash", span_hash},
            {"byte_start", begin}, {"byte_end", end}, {"start_line", ranged ? first : 1}, {"end_line", end_line},
            {"target_symbol", declaration ? declaration->symbol_name : link->target},
            {"range_origin", declaration ? "query-matched-declaration" : origin}};
        if (!selected_only) {
            body["source_path"] = link->path;
            body["source_line"] = link->line;
            body["relation_kind"] = link->kind;
            // Keep equal component names from different modules distinct
            // when the client counts the examples that fit its final view.
            if (incoming && script_site_kind(link->kind))
                body["target_path"] = link->resolved_path;
        }
        append_body(std::move(body), text, offsets, selected_only ? "selected" : "related");
    }
    // Keep selected locators stable. The compact view schedules text by intent.
    auto& bodies = context["bodies"];
    const auto extra = bodies.begin() + static_cast<std::ptrdiff_t>(selected_count);
    if (selected_only) std::rotate(bodies.begin(), extra, bodies.end());
    else std::stable_partition(extra, bodies.end(),
        [](const Json& body) { return body.at("range_origin") == "query-matched-declaration"; });
    context["relations_omitted"] = context.at("eligible_relations").get<std::size_t>() - context["relations"].size();
    context["materialization_source_bytes"] = source_bytes;
    context["collection_complete"] = !selected_only && !candidates.empty() && context["omissions"].empty() &&
        std::all_of(context["bodies"].begin(), context["bodies"].end(),
            [](const Json& body) { return body.at("state") == "complete"; }) &&
        context["relations_omitted"] == 0 && std::all_of(context["relation_inventories"].begin(),
        context["relation_inventories"].end(), [](const Json& row) { return row.at("complete") == true; });
    require_context(context.dump().size() <= kContextBytes);
    return context;
}
}
