#include "source_context.h"
#include "context_internal.h"
#include "source_read.h"
#include "source_relations.h"

namespace shin::context {
namespace {
constexpr std::size_t kContextBytes = 32 * 1024;
constexpr std::size_t kRelatedFileBytes = 4096;
constexpr std::size_t kRelatedBodies = 4;
constexpr std::size_t kLinks = 16;
constexpr std::size_t kIncomingSites = 2;
constexpr std::size_t kSourceBytes = 4 * 1024 * 1024;

void require_context(bool condition) {
    if (!condition) throw CliError("source-context-binding", "source-context",
        "Source context could not preserve its bounded publication binding.", 1, false,
        "Use a current, complete source publication.");
}
}

Json collect_source_context(const RuntimeOptions& options, const std::string& snapshot,
                            const Json& candidates, const std::map<std::string, std::string>& sources,
                            const std::optional<std::vector<std::string>>& incoming_terms) {
    require_context(candidates.is_array() && candidates.size() <= 8);
    Json context = {{"policy", "selected-source-and-declared-target-ranges-v4"},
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
    const auto append_body = [&](Json body, const std::string& text,
                                 const std::vector<std::size_t>& offsets, const char* role) {
        const auto& redaction = contents.at(body.at("path").get_ref<const std::string&>()).redaction;
        body["text"] = text;
        body["role"] = role;
        body["evidence_kind"] = "source-code";
        body["verification_level"] = "source-observed";
        redaction.annotate_body(body, offsets, body.at("byte_start"), body.at("byte_end"));
        context["bodies"].push_back(std::move(body));
        // Reserve space for bounded metadata; never clip an evidence body.
        if (context["bodies"].dump().size() > 16 * 1024) {
            const auto rejected = context["bodies"].back();
            const auto path = rejected.at("path").get<std::string>();
            context["bodies"].erase(context["bodies"].size() - 1);
            omit(path, "serialized-body-budget", role);
            // Keep the exact missing declaration address, not its rejected text.
            // Otherwise a bounded follow-up cannot distinguish targets in a file.
            for (const char* key : {"start_line", "end_line", "target_symbol"})
                if (rejected.contains(key)) context["omissions"].back()[key] = rejected.at(key);
        }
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
    // Reuse the resolved publication graph, but select range-owned edges before
    // applying delivery limits. A file-wide inspect preview can omit these edges.
    auto inspection = [&]() -> RetrievalSession {
        if (options.generated_snapshot)
            return RetrievalSession(options.generated_snapshot, RetrievalSessionOpenMode::verified_snapshot);
        return RetrievalSession(options, RetrievalSessionOpenMode::verified_snapshot);
    }();
    require_context(inspection.freshness().snapshot_id == snapshot);
    const auto graph = load_source_graph(options);
    struct RelatedLink { const LinkRow* link; bool incoming; };
    std::vector<RelatedLink> retained;
    std::size_t incoming_count = 0;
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
        const bool named_target = incoming && std::any_of(edges->second.begin(), edges->second.end(),
            [&](std::size_t index) { return names_target(graph.links.at(index)); });
        const auto select_edge = [&](std::size_t index) {
            const auto& link = graph.links.at(index);
            if (!source_relation_kind(link.kind)) return;
            // Incoming references must point to a declaration. A name in the
            // question selects that declaration even if a neighboring source
            // range ranked above it.
            if (incoming && link.target_start_line <= 0) return;
            const int first = incoming ? link.target_start_line : link.line;
            const int last = incoming ? link.target_end_line : link.line;
            const bool selected_owner = named_target ? names_target(link) : std::any_of(candidates.begin(), candidates.end(), [&](const Json& c) {
                return c.at("path") == seed && c.at("start_line").get<int>() <= last &&
                       first <= c.at("end_line").get<int>();
            });
            if (!selected_owner) return;
            ++total;
            context["eligible_relations"] = context.at("eligible_relations").get<std::size_t>() + 1;
            if (context["relations"].size() == kLinks || (incoming && incoming_count == kIncomingSites)) return;
            if (incoming) ++incoming_count;
            ++returned;
            context["relations"].push_back({{"direction", incoming ? "incoming" : "outgoing"},
                {"path", incoming ? link.path : link.resolved_path},
                {"source_path", link.path}, {"source_line", link.line}, {"target_path", link.resolved_path},
                {"kind", link.kind}, {"status", link.status}});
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
        // call sites before filling it with other declared references.
        if (incoming) for (const auto index : edges->second) {
            if (graph.links.at(index).kind == "source-call") select_edge(index);
        }
        for (const auto index : edges->second) {
            if (!incoming || graph.links.at(index).kind != "source-call") select_edge(index);
        }
        context["relation_inventories"].push_back({{"path", seed},
            {"scope", incoming ? "incoming-declared-references" : "selected-source-ranges"},
            {"returned", returned}, {"total", total}, {"omitted", total - returned}, {"complete", total == returned}});
    };
    if (incoming_terms) for (const auto& seed : seeds) select_relations(seed, true);
    for (const auto& seed : seeds) select_relations(seed, false);
    // Keep existing payload delivery ahead of newly available declaration ranges.
    std::stable_partition(retained.begin() + static_cast<std::ptrdiff_t>(incoming_count), retained.end(),
                          [](const RelatedLink& related) { return related.link->target_start_line == 0; });
    std::set<std::tuple<std::string, int, int>> related;
    std::size_t attempted_related = 0;
    for (const auto& [link, incoming] : retained) {
        const auto& path = incoming ? link->path : link->resolved_path;
        const int first = incoming ? link->line : link->target_start_line;
        const int last = incoming ? link->line : link->target_end_line;
        if (!related.emplace(path, first, last).second) continue;
        const bool ranged = first > 0;
        const auto omit_related = [&](const char* reason) {
            omit(path, reason, "related");
            if (ranged) {
                auto& item = context["omissions"].back();
                item["start_line"] = first;
                item["end_line"] = last;
                item["target_symbol"] = link->target;
            }
        };
        if (!sources.contains(path)) { omit_related("not-scanned-source"); continue; }
        if (attempted_related == kRelatedBodies && !contents.contains(path)) { omit_related("related-body-budget"); continue; }
        const auto& materialized = read(path);
        const auto& content = materialized.text;
        const auto offsets = source_line_offsets(content);
        const auto text = ranged ? source_physical_range(content, offsets, first, last) : content;
        const auto begin = ranged ? offsets.at(static_cast<std::size_t>(first - 1)) : 0;
        const auto end = begin + text.size();
        const bool covered = std::any_of(context["bodies"].begin(), context["bodies"].end(), [&](const Json& body) {
            return body.at("path") == path && body.at("byte_start").get<std::size_t>() <= begin &&
                   body.at("byte_end").get<std::size_t>() >= end;
        });
        // Keep a precise, typed call locator even when a ranked fragment
        // already contains the line along with unrelated source.
        if (covered && !(incoming && link->kind == "source-call")) continue;
        if (attempted_related == kRelatedBodies) { omit_related("related-body-budget"); continue; }
        ++attempted_related;
        if (materialized.redaction.intersects(begin, end) && trim(text).empty()) { omit_related("redacted"); continue; }
        if (text.size() > kRelatedFileBytes) { omit_related(ranged ? "related-range-too-large" : "related-file-too-large"); continue; }
        const auto end_line = ranged ? static_cast<std::size_t>(last) : content.empty() ? std::size_t{1} :
            static_cast<std::size_t>(std::upper_bound(offsets.begin(), offsets.end(), content.size() - 1) - offsets.begin());
        append_body({{"path", path}, {"source_content_hash", sources.at(path)}, {"span_hash", fnv1a64(text)},
            {"byte_start", begin}, {"byte_end", end}, {"start_line", ranged ? first : 1}, {"end_line", end_line},
            {"source_path", link->path}, {"source_line", link->line}, {"target_symbol", link->target},
            {"relation_kind", link->kind},
            {"range_origin", incoming ? "declared-reference-site" : ranged ? link->target_range_origin : "whole-related-file"}},
            text, offsets, "related");
    }
    context["relations_omitted"] = context.at("eligible_relations").get<std::size_t>() - context["relations"].size();
    context["materialization_source_bytes"] = source_bytes;
    context["collection_complete"] = !candidates.empty() && context["omissions"].empty() &&
        std::all_of(context["bodies"].begin(), context["bodies"].end(),
            [](const Json& body) { return body.at("state") == "complete"; }) &&
        context["relations_omitted"] == 0 && std::all_of(context["relation_inventories"].begin(),
        context["relation_inventories"].end(), [](const Json& row) { return row.at("complete") == true; });
    require_context(context.dump().size() <= kContextBytes);
    return context;
}
}
