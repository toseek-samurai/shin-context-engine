#include "context_internal.h"
#include "source_relations.h"

#include <tuple>

namespace shin::context {
namespace {

constexpr std::size_t kInspectRecords = 64;
constexpr std::size_t kInspectBytes = 64 * 1024;
constexpr std::size_t kInspectRelations = 16;
constexpr std::size_t kInspectRelationBytes = 8 * 1024;

void relation_coverage(Json& result) {
    result["returned"] = result.at("items").size();
    result["omitted"] = result.at("total").get<std::size_t>() - result.at("items").size();
    result["complete"] = result.at("omitted") == 0;
}

// A cursor is a stateless position, never authority to read a project.
// Binding it to the original request also prevents mixing file and symbol pages.
std::string cursor_for(const std::string& root, const std::string& snapshot, const std::string& path,
                       const std::string& symbol, std::size_t offset) {
    const auto key = Json::array({"inspect-v1", root, snapshot, path, symbol, offset}).dump();
    return "i1." + std::to_string(offset) + "." + fnv1a64(key);
}

[[noreturn]] void invalid_cursor() {
    throw_usage_error("invalid-inspect-cursor", "Use the exact next_cursor with the same project, snapshot, path and symbol.");
}

std::size_t cursor_offset(const std::string& cursor, const std::string& root, const std::string& snapshot,
                          const std::string& path, const std::string& symbol) {
    if (cursor.empty()) return 0;
    if (cursor.size() > 64 || !cursor.starts_with("i1.")) invalid_cursor();
    const auto separator = cursor.find('.', 3);
    if (separator == std::string::npos) invalid_cursor();
    std::size_t offset = 0;
    const auto [end, ec] = std::from_chars(cursor.data() + 3, cursor.data() + separator, offset);
    if (ec != std::errc{} || end != cursor.data() + separator || !offset ||
        cursor != cursor_for(root, snapshot, path, symbol, offset)) invalid_cursor();
    return offset;
}

// Take one site per component before second sites. Keep the sample bounded
// even when a module has thousands of callers. Remaining edges keep their order.
std::vector<std::size_t> sample_sites(const SourceGraph& graph, const std::string& path) {
    constexpr auto limit = kInspectRelations / 2;
    const auto edges = graph.incoming.find(path);
    if (edges == graph.incoming.end()) return {};
    std::map<std::string_view, std::size_t> counts;
    std::array<std::vector<std::size_t>, limit> rounds;
    for (auto index : edges->second) {
        const auto& link = graph.links.at(index);
        if (!jsx_usage_site(link)) continue;
        auto& count = counts[link.target];
        if (count < limit) rounds[count++].push_back(index);
        if (counts.size() == limit) break;
    }
    std::vector<std::size_t> result;
    for (const auto& round : rounds) {
        for (auto index : round) {
            result.push_back(index);
            if (result.size() == limit) return result;
        }
    }
    return result;
}

Json inspect_relations(const RuntimeOptions& options, const std::string& path, const std::string& symbol,
                       std::size_t offset) {
    const auto graph = load_source_graph(options);
    Json result = {{"scope", symbol.empty() ? "one-hop-resolved-declared-links" : "incoming-jsx-sites"},
        {"compiler_semantics", false}, {"max_records", kInspectRelations}, {"max_bytes", kInspectRelationBytes},
        {"items", Json::array()}, {"offset", offset}};
    if (!symbol.empty()) result["symbol"] = symbol;
    const auto priority = symbol.empty() ? sample_sites(graph, path) : std::vector<std::size_t>{};
    std::size_t total = 0;
    auto& items = result["items"];
    const auto append = [&](const LinkRow& link, bool outgoing) {
        const auto& neighbor = outgoing ? link.resolved_path : link.path;
        if (neighbor == path) return;
        if (total++ < offset || items.size() == kInspectRelations) return;
        items.push_back({{"direction", outgoing ? "outgoing" : "incoming"},
            {"path", neighbor}, {"source_path", link.path}, {"source_line", link.line},
            {"target_path", link.resolved_path}, {"kind", link.kind}, {"status", link.status}});
        if (link.target_start_line > 0) {
            auto& edge = items.back();
            edge["target_start_line"] = link.target_start_line;
            edge["target_end_line"] = link.target_end_line;
            edge["target_range_origin"] = link.target_range_origin;
            if (link.kind == "source-jsx") edge["target_symbol"] = link.target;
        }
    };
    for (auto index : priority) append(graph.links.at(index), false);
    if (symbol.empty()) {
        const auto outgoing = graph.outgoing.find(path);
        if (outgoing != graph.outgoing.end())
            for (auto index : outgoing->second) append(graph.links.at(index), true);
    }
    if (const auto incoming = graph.incoming.find(path); incoming != graph.incoming.end()) {
        for (auto index : incoming->second) {
            const auto& link = graph.links.at(index);
            if (!symbol.empty() && (!jsx_usage_site(link) || link.target != symbol)) continue;
            if (std::find(priority.begin(), priority.end(), index) == priority.end()) append(link, false);
        }
    }
    if (offset && offset >= total) invalid_cursor();
    result["total"] = total;
    relation_coverage(result);
    while (result.dump(2).size() > kInspectRelationBytes && !items.empty()) {
        items.erase(items.size() - 1);
        relation_coverage(result);
    }
    return result;
}

void validate_inspect_path(const std::string& path) {
    if (path.size() > 4096 || !profile_relative_path_valid(path) ||
        fs::path(path).lexically_normal().generic_string() != path ||
        std::any_of(path.begin(), path.end(), [](unsigned char c) { return c < 32 || c == 127; })) {
        throw_usage_error("invalid-inspect-path", "inspect requires one canonical repository-relative file path.");
    }
}

}  // namespace

Json inspection_relation_page(const Json& inspection, std::size_t delivered) {
    const auto& links = inspection.at("relations");
    const auto total = links.at("total").get<std::size_t>();
    const auto offset = links.at("offset").get<std::size_t>();
    if (offset > total || delivered > total - offset || delivered > links.at("items").size())
        throw std::logic_error("Invalid inspection page coverage.");
    const auto symbol = links.value("symbol", std::string{});
    const auto next = offset + delivered;
    Json page = {{"offset", offset}, {"returned", delivered}, {"total", total}, {"remaining", total - next},
                 {"scope", links.at("scope")}, {"next_cursor", nullptr}};
    if (!symbol.empty()) page["symbol"] = symbol;
    if (next < total && delivered)
        page["next_cursor"] = cursor_for(inspection.at("root"), inspection.at("snapshot_id"),
                                         inspection.at("path"), symbol, next);
    return page;
}

Json RetrievalSession::inspect(const std::string& path, const std::string& symbol, const std::string& cursor) const {
    validate_inspect_path(path);
    verify_project_exclusions();
    if (symbol.size() > 128 || std::any_of(symbol.begin(), symbol.end(), [](unsigned char c) {
            return c < 128 && !is_ascii_alnum(c) && c != '_' && c != '$';
        }))
        throw_usage_error("invalid-inspect-symbol", "Use an exact JSX declaration name of up to 128 bytes.");
    const auto offset = cursor_offset(cursor, options_.root.generic_string(), freshness_.snapshot_id, path, symbol);
    // Cursor pages enumerate links only. The declaration probe is bounded
    // independently and does not participate in resolving or verifying edges.
    GeneratedPathProbe probe;
    if (!offset) probe = probe_generated_path(options_, path, kInspectRecords);
    else probe.complete = false;
    std::vector<Json> records;
    records.reserve(probe.sections.size() + probe.facts.size());
    for (const auto& row : probe.sections) {
        if (!symbol.empty()) continue;
        records.push_back({{"record_type", row.row_type}, {"document_id", row.document_id},
            {"path", row.path}, {"title", row.heading}, {"anchor", row.anchor},
            {"chunk_index", row.chunk_index}, {"start_line", row.start_line}, {"end_line", row.end_line},
            {"status", row.status}, {"authority_level", row.authority_level},
            {"evidence_kind", row.evidence_kind}, {"verification_level", row.verification_level}});
    }
    for (const auto& row : probe.facts) {
        if (!symbol.empty() && row.symbol_name != symbol) continue;
        Json record = {{"record_type", row.record_type}, {"id", row.id}, {"path", row.path},
            {"title", row.title}, {"start_line", row.start_line}, {"end_line", row.end_line},
            {"source", row.source}, {"status", row.status}, {"authority_level", row.authority_level},
            {"evidence_kind", row.evidence_kind}, {"verification_level", row.verification_level}};
        if (!row.symbol_name.empty()) record["symbol_name"] = row.symbol_name;
        if (!row.span_hash.empty()) record["span_hash"] = row.span_hash;
        if (!row.range_origin.empty()) record["range_origin"] = row.range_origin;
        records.push_back(std::move(record));
    }
    std::sort(records.begin(), records.end(), [](const Json& left, const Json& right) {
        const auto key = [](const Json& row) {
            return std::tuple(row.at("start_line").get<int>(), row.at("end_line").get<int>(),
                              row.at("record_type").get<std::string>(), row.dump());
        };
        return key(left) < key(right);
    });
    Json result = make_result_document("shin.file-inspection.v1", "inspect", true);
    result.update({{"profile", options_.profile.id}, {"root", options_.root.generic_string()},
        {"path", path}, {"index_mode", "generated-index"}, {"snapshot_id", freshness_.snapshot_id},
        {"index_freshness", index_freshness_json(freshness_)},
        {"limits", {{"max_records", kInspectRecords}, {"max_output_bytes", kInspectBytes},
                    {"max_rows_per_store", kInspectRecords}}},
        {"interpretation", {{"scope", "indexed-records-only"}, {"order", "source-range-not-relevance"},
                            {"source_inspection_required", true}, {"answer_completeness", "not-asserted"}}},
        {"records", Json::array()}, {"relations", inspect_relations(options_, path, symbol, offset)}});
    auto& output = result["records"];
    const auto update_coverage = [&] {
        result["coverage"] = {{"complete", probe.complete && output.size() == records.size()},
            {"probed_records", records.size()}, {"returned_records", output.size()},
            {"omitted_probed_records", records.size() - output.size()},
            {"unprobed_records", probe.complete ? Json(0) : Json(nullptr)}};
    };
    for (std::size_t i = 0; i < std::min(kInspectRecords, records.size()); ++i)
        output.push_back(std::move(records[i]));
    update_coverage();
    const auto& relations = result.at("relations");
    const auto& items = relations.at("items");
    result["relation_page"] = inspection_relation_page(result, items.size());
    // Relations already have a separate 8 KiB cap. Preserve that page even
    // when the declaration inventory exhausts the larger envelope.
    while (result.dump(2).size() + 1 > kInspectBytes && !output.empty()) {
        output.erase(output.size() - 1);
        update_coverage();
    }
    if (items.empty() && relations.at("total") != 0)
        throw_usage_error("inspect-page-budget", "A relation exceeds the inspection byte limit.");
    if (result.dump(2).size() + 1 > kInspectBytes)
        throw CliError("inspect-output-budget", "resource", "Inspection envelope exceeds its byte budget.", 1,
                       false, "Use a shorter explicit repository and publication route.");
    verify_project_exclusions();
    return result;
}

int run_inspect(const RuntimeOptions& options, const std::vector<std::string>& args) {
    const auto invalid = [] {
        throw_usage_error("invalid-inspect-arguments", "Use inspect PATH [--symbol NAME] [--cursor TOKEN] [--require-current].");
    };
    if (args.empty()) invalid();
    bool current = false;
    std::string symbol, cursor;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--require-current" && !current) { current = true; continue; }
        if (i + 1 == args.size() || args[i + 1].empty() || args[i + 1].starts_with("--")) invalid();
        if (args[i] == "--symbol" && symbol.empty()) symbol = args[++i];
        else if (args[i] == "--cursor" && cursor.empty()) cursor = args[++i];
        else invalid();
    }
    validate_inspect_path(args.front());
    RetrievalSession session(options, current ? RetrievalSessionOpenMode::verified_current
                                              : RetrievalSessionOpenMode::verified_snapshot);
    emit_json_document(std::cout, session.inspect(args.front(), symbol, cursor));
    return 0;
}

}  // namespace shin::context
