#include "source_view.h"
#include "source_read.h"
#include "source_evidence.h"
#include "retrieval_session.h"

#include <algorithm>
#include <array>

namespace shin::observer {
namespace {
void require_view(bool condition) {
    if (!condition) throw Error("source-view-invalid", "Cannot render a complete bounded source view.");
}

// Only consecutive path-only omissions share a descriptor. Keep order,
// multiplicity, full paths and every individual range or symbol intact.
std::string omission_rows(const Json& items, bool compact, std::size_t& saved) {
    std::string result;
    for (std::size_t i = 0; i < items.size();) {
        const auto& item = items.at(i);
        auto row = "OMISSION " + item.dump() + "\n";
        ++i;
        if (compact && item.size() == 3 && item.contains("path") && item.contains("role") && item.contains("reason")) {
            Json group{{"paths", Json::array({item.at("path")})}, {"role", item.at("role")}, {"reason", item.at("reason")}};
            auto original = row.size();
            while (i < items.size()) {
                const auto& next = items.at(i);
                if (next.size() != 3 || !next.contains("path") || next.value("role", Json()) != item.at("role") ||
                    next.value("reason", Json()) != item.at("reason")) break;
                group["paths"].push_back(next.at("path"));
                auto joined = "OMISSION " + group.dump() + "\n";
                if (joined.size() > 1901) break;
                original += next.dump().size() + 10;
                row = std::move(joined);
                ++i;
            }
            saved += original - row.size();
        }
        result += row;
    }
    return result;
}

void check_inventory_view(const std::string& output, std::size_t maximum_bytes) {
    require_view(output.size() <= maximum_bytes);
    std::size_t begin = 0;
    while (begin < output.size()) {
        const auto end = output.find('\n', begin);
        require_view(end != std::string::npos && end - begin <= 1900);
        begin = end + 1;
    }
}

std::string inventory_view(const Json& result, const Json& native, std::size_t maximum_bytes) {
    if (native.contains("analysis")) {
        require_view(native.at("ok") == true && native.at("analysis").at("items").is_array());
        Json view = {{"schema_version", "shin.source-analysis-view.v1"}, {"project", result.at("project_id")},
            {"workspace", result.at("workspace_id")}, {"binding", result.at("binding_key")},
            {"snapshot_id", native.at("snapshot_id")}, {"path", native.at("path")},
            {"live_source_verified", true}, {"answer_complete", false}, {"max_bytes", maximum_bytes},
            {"analysis", native.at("analysis")}};
        const auto output = view.dump(0) + "\n";
        check_inventory_view(output, maximum_bytes);
        return output;
    }
    require_view(native.at("ok") == true && native.at("records").is_array());
    Json view = {{"schema_version", "shin.source-inventory-view.v1"},
        {"project", result.at("project_id")}, {"workspace", result.at("workspace_id")},
        {"binding", result.at("binding_key")}, {"snapshot_id", native.at("snapshot_id")},
        {"path", native.at("path")}, {"live_source_verified", true}, {"answer_complete", false},
        {"scope", "indexed-records-and-resolved-declared-links; not compiler semantics"},
        {"native_coverage", native.at("coverage")},
        {"native_relation_coverage", {{"total", native.at("relations").at("total")},
            {"omitted", native.at("relations").at("omitted")}, {"complete", native.at("relations").at("complete")}}},
        {"records", Json::array()}, {"relations", native.at("relations").at("items")},
        {"view", {{"max_bytes", maximum_bytes}, {"omitted_records", 0}, {"omitted_relations", 0}}}};
    for (const auto& record : native.at("records")) {
        Json row;
        for (const char* key : {"id", "record_type", "start_line", "end_line", "evidence_kind", "verification_level"})
            if (record.contains(key)) row[key] = record.at(key);
        row["name"] = record.contains("symbol_name") ? record.at("symbol_name") : record.at("title");
        view["records"].push_back(std::move(row));
    }
    view["relation_page"] = native.at("relation_page");
    auto output = view.dump(2) + "\n";
    // Drop indentation before dropping evidence. Keep line breaks so the
    // transport's per-line bound still applies to individual fields.
    if (output.size() > maximum_bytes) output = view.dump(0) + "\n";
    const auto& edges = view.at("relations");
    // Preserve a prefix so the next cursor always follows the last delivered
    // edge. File overviews share space with declarations. Symbol pages focus
    // on callers, even in modules with many sibling declarations.
    std::size_t reserve = edges.empty() ? 0 : 1;
    if (native.at("relations").contains("symbol")) {
        reserve = edges.size();
    } else if (output.size() > maximum_bytes) {
        std::size_t bytes = 0;
        for (std::size_t i = 0; i < edges.size(); ++i) {
            const auto& edge = edges.at(i);
            if (edge.at("direction") != "incoming" ||
                (edge.at("kind") != "source-jsx" && edge.at("kind") != "source-call")) break;
            bytes += edge.dump(0).size() + 2;
            if (bytes > maximum_bytes / 2) break;
            reserve = i + 1;
        }
    }
    const auto trim = [&](const char* field, std::size_t minimum) {
        auto& rows = view.at(field);
        auto& omitted = view.at("view").at(std::string("omitted_") + field);
        while (output.size() > maximum_bytes && rows.size() > minimum) {
            rows.erase(rows.size() - 1);
            omitted = omitted.get<std::size_t>() + 1;
            if (std::string_view(field) == "relations")
                view["relation_page"] = shin::context::inspection_relation_page(native, rows.size());
            output = view.dump(0) + "\n";
        }
    };
    trim("relations", reserve);
    trim("records", 0);
    trim("relations", 1);
    if (output.size() > maximum_bytes && !edges.empty())
        throw Error("inspect-page-budget", "The next relation exceeds the inspection view limit.");
    check_inventory_view(output, maximum_bytes);
    return output;
}

// A plain source line needs just the surrounding quotes and an optional
// escaped LF. Keep UTF-8 validation and every other escape in the JSON library.
void append_segment(std::string& out, std::string_view segment) {
    const bool newline = segment.ends_with('\n');
    const auto plain = segment.substr(0, segment.size() - newline);
    if (std::all_of(plain.begin(), plain.end(), [](unsigned char c) {
            return c >= 0x20 && c < 0x7f && c != '"' && c != '\\';
        })) {
        out.push_back('"');
        out.append(plain);
        if (newline) out += "\\n";
        out.push_back('"');
    } else {
        out += Json(segment).dump();
    }
}

std::string lines(const Json& body, bool group_lines = false) {
    const auto& text = body.at("text").get_ref<const std::string&>();
    require_view(body.at("state") == "complete");
    std::string result;
    result.reserve(text.size());
    std::size_t begin = 0, line = body.at("start_line").get<std::size_t>();
    bool first_segment = true;
    while (begin < text.size()) {
        auto newline = text.find('\n', begin);
        auto line_end = newline == std::string::npos ? text.size() : newline + 1;
        // The label gives the start of a JSON segment. Combine only complete
        // following lines. Keep the original byte and UTF-8 segment limits.
        std::size_t advance = 1;
        if (group_lines && first_segment) {
            while (advance < 8 && line_end < text.size() && line_end < begin + 256) {
                const auto next = text.find('\n', line_end);
                const auto stop = next == std::string::npos ? text.size() : next + 1;
                if (stop > begin + 256) break;
                ++advance;
                newline = next;
                line_end = stop;
            }
        }
        auto end = std::min(begin + 256, line_end);
        // Segment long physical lines at UTF8 boundaries; quoted segments retain
        // original line endings, tabs and byte offsets without terminal controls.
        while (end < line_end && (static_cast<unsigned char>(text[end]) & 0xc0U) == 0x80U) --end;
        require_view(end > begin);
        result.push_back('L');
        result += std::to_string(line);
        result.push_back('+');
        result += std::to_string(begin);
        result.push_back(' ');
        append_segment(result, std::string_view(text).substr(begin, end - begin));
        result.push_back('\n');
        begin = end;
        first_segment = begin == line_end;
        if (begin == line_end && newline != std::string::npos) line += advance;
    }
    return result;
}
}

SourceViewProjection project_source_view(const Json& result, std::size_t maximum_bytes, const Json* native_source) {
    require_view(maximum_bytes >= 2048 && maximum_bytes <= 32768 &&
                 result.at("live_source_verified") == true);
    const auto schema = result.at("schema_version").get<std::string>();
    const auto source = [&](const char* key) -> const Json& {
        require_view(!native_source || !result.contains(key));
        return native_source ? *native_source : result.at(key);
    };
    if (schema == "shin.observer-source-inspection.v1")
        return {inventory_view(result, source("source_inspection"), maximum_bytes), nullptr};
    const bool context = schema == "shin.observer-source-context.v1";
    require_view(context || schema == "shin.observer-source-read.v1");
    const auto& native = source(context ? "source_context" : "source_read");
    const auto& evidence = native.at(context ? "context" : "evidence");
    const auto& bodies = evidence.at("bodies");
    require_view(bodies.is_array() && bodies.size() <= 12 && native.at("ok") == true);
    const auto upstream = evidence.at("omissions").size();
    const bool complete = context ? evidence.at("collection_complete").get<bool>() : native.at("complete").get<bool>();
    Json header = {{"schema_version", context ? "shin.source-view.v2" : "shin.source-view.v1"}, {"project", result.at("project_id")},
        {"workspace", result.at("workspace_id")}, {"binding", result.at("binding_key")},
        {"snapshot_id", native.at("snapshot_id")}, {"source_observed", true}, {"answer_complete", false},
        {"native_collection_complete", complete}, {"upstream_omissions", upstream},
        {"bodies", bodies.size()}, {"max_bytes", maximum_bytes}};
    // Plan once with the full locator schema. Spend any space saved by a
    // sparse header only on additional bodies, never at the expense of an
    // already fitting (possibly shorter) lower-ranked example.
    constexpr std::string_view paths =
        "Paths belong to this Observer binding. SOURCE gives locators; TEXT gives JSON-quoted source segments.\n";
    constexpr std::string_view coordinates =
        "L<number>+<body-byte-offset> labels physical source lines. Join decoded JSON segments for exact bytes; fragments may start/end inside a line.\n";
    constexpr std::string_view columns =
        "Locator arrays follow locator_columns; null means an absent field.\n";
    constexpr std::string_view short_guide =
        "Read SOURCE paths within this binding. Arrays follow locator_columns (null = absent).\n"
        "Join JSON segments in TEXT by L<line>+<body-byte-offset>. Fragments may start or end mid-line.\n";
    constexpr std::string_view grouped_guide =
        "Use SOURCE within this binding, locator_columns (null = absent).\n"
        "Join TEXT JSON segments. L<line>+<body-byte> marks the start. Count decoded newlines. Ends may be mid-line.\n";
    static_assert(grouped_guide.size() <= short_guide.size());
    static_assert(paths.size() + columns.size() + coordinates.size() >= short_guide.size());
    std::size_t saved = 0;
    std::vector<std::string> locator_columns = {"path", "start_line", "end_line", "byte_start", "byte_end",
        "range_origin", "source_content_hash", "span_hash", "state", "role"};
    for (const auto* key : {"reason", "source_path", "source_line", "target_symbol", "relation_kind"}) {
        if (context && std::none_of(bodies.begin(), bodies.end(), [key](const Json& row) { return row.contains(key); })) {
            saved += std::string_view(key).size() + 3 + 5 * bodies.size(); // ,"column" and ,null
        } else locator_columns.emplace_back(key);
    }
    if (context) {
        saved += paths.size() + coordinates.size() + columns.size() - short_guide.size();
        if (std::any_of(bodies.begin(), bodies.end(), [](const Json& row) { return row.contains("jsx_consumer_files"); }))
            locator_columns.emplace_back("jsx_consumer_files");
        if (evidence.contains("file_coverage")) header["file_coverage"] = evidence.at("file_coverage");
        header["audit_relations"] = evidence.at("relations").size();
        header["body_selection"] = evidence.value("policy", "") == "verified-selected-spans" ?
            "verified-selected-spans" : "intent-then-ranked-fragments-v2";
        header["locator_columns"] = locator_columns;
    }
    std::string output = "SHIN " + header.dump() + "\n";
    const auto guide_at = output.size();
    if (context) output += short_guide;
    else { output += paths; output += coordinates; }
    for (const auto& body : bodies)
        require_view(body.at("state") == "complete" && body.at("text").is_string());
    constexpr std::string_view note =
        "Not execution/answer proof. For omitted target_symbol, query that symbol; otherwise inspect/read the returned path.\n";
    output += note;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto& body = bodies[i];
        Json locator = context ? Json::array() : Json::object();
        for (const auto& key : locator_columns) {
            if (context) locator.push_back(body.contains(key) ? body.at(key) : Json(nullptr));
            else if (body.contains(key)) locator[key] = body.at(key);
        }
        output += "SOURCE " + std::to_string(i + 1) + " " + locator.dump() + "\n";
    }
    std::size_t omission_savings = 0;
    output += omission_rows(evidence.at("omissions"), context, omission_savings);
    // Bound the receipt from its schema and maximum inventories, not a fixed
    // allowance that can unnecessarily displace an otherwise fitting body.
    Json all_numbers = Json::array();
    for (std::size_t i = 0; i < bodies.size(); ++i) all_numbers.push_back(i + 1);
    const Json largest_receipt = {{"sha256", std::string(64, '0')}, {"payload_bytes", maximum_bytes},
        {"shown", all_numbers}, {"omitted_for_view_budget", Json::array()},
        {"all_native_bodies_shown", false}, {"answer_complete", false}};
    const auto receipt_reserve = largest_receipt.dump().size() + 5;
    require_view(output.size() + receipt_reserve <= maximum_bytes);
    Json shown = Json::array(), omitted = Json::array();
    std::vector<std::size_t> order;
    order.reserve(bodies.size());
    for (std::size_t i = 0; i < bodies.size(); ++i) order.push_back(i);
    if (context && evidence.value("policy", "") != "verified-selected-spans") {
        const bool incoming = evidence.value("relation_scope", "") ==
                              "selected-ranges-and-incoming-declared-references";
        const auto pair = std::find_if(bodies.begin(), bodies.end(), [](const Json& body) {
            const auto origin = body.value("range_origin", "");
            return body.value("role", "") == "related" &&
                   (origin == "local-call-window" || origin == "local-function-definition");
        });
        // If a question names a related target, show the selected code
        // using it before secondary windows. A path alone cannot do this:
        // require both the recorded line and the spelling in the excerpt.
        std::array<bool, 12> witness{};
        if (!incoming && native.contains("results") && native.at("results").size() == 1) {
            const auto question = native.at("results").front().value("query", "");
            // Promote at most one otherwise displaced site. Preserve the
            // first result, verified operations and incoming-call ordering.
            for (std::size_t i = 0; i < bodies.size(); ++i) {
                const auto& site = bodies[i];
                if (site.at("role") == "selected" && site.at("state") == "complete" &&
                    shin::context::named_owner_excerpt(question, site.at("path").get_ref<const std::string&>(),
                                                        site.at("text").get_ref<const std::string&>())) {
                    witness[i] = true;
                    break;
                }
            }
            for (const auto& target : bodies) {
                if (target.value("role", "") != "related" || !target.contains("source_line") ||
                    !target.contains("source_path")) continue;
                const auto symbol = target.value("target_symbol", "");
                if (!shin::context::mentions_identifier(question, symbol)) continue;
                const int line = target.at("source_line");
                for (std::size_t i = 0; i < bodies.size(); ++i) {
                    const auto& site = bodies[i];
                    if (site.at("role") == "selected" && site.at("path") == target.at("source_path") &&
                        site.at("start_line") <= line && line <= site.at("end_line") &&
                        shin::context::mentions_identifier(site.at("text").get_ref<const std::string&>(), symbol))
                        witness[i] = true;
                }
            }
        }
        // Only change TEXT delivery order. Preserve SOURCE numbering, whole
        // bodies and the exact receipt for every omission.
        const auto rank = [&](std::size_t i) {
            const auto& body = bodies[i];
            const auto origin = body.value("range_origin", "");
            if (!incoming && (origin == "operation-window" || origin == "test-declaration-window" ||
                              origin == "test-assertion-window" || body.value("guarded_operation", false))) return 0;
            if (body.value("role", "") == "related") {
                if (incoming)
                    return origin == "declared-reference-site" ? 0 : 5;
                if (origin == "query-matched-declaration") return 0;
                if (origin == "compound-name-window") return 2;
                if (origin == "local-function-definition" || origin == "local-call-window") return 1;
                if (origin == "whole-related-file") return 5;
                return body.at("state") == "complete" ? 3 : 5;
            }
            // A verified definition competes ahead of additional lexical
            // windows. Keep the leading excerpt and exact audit order.
            if (i == 0 || witness[i] || origin == "call-site-window" || (!incoming && origin == "referenced-definition")) return 1;
            if (!incoming && pair != bodies.end() && body.at("path") == pair->at("path")) return 1;
            if (origin == "named-operation-window" || origin == "implementation-window" ||
                origin == "implementation-detail" || origin == "referenced-definition" ||
                origin == "documented-key") return 2;
            return !incoming && body.value("also_related", false) ? 3 : 4;
        };
        std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) { return rank(a) < rank(b); });
    }
    const auto room = maximum_bytes - output.size() - receipt_reserve;
    const auto space = room - std::min(room, omission_savings);
    auto available = space - std::min(saved, space);
    std::vector<std::string> blocks(bodies.size());
    std::vector<bool> include(bodies.size());
    for (const auto i : order) {
        const auto& body = bodies[i];
        auto block = "TEXT " + std::to_string(i + 1) + "\n" + lines(body);
        if (block.size() <= available) {
            include[i] = true;
            available -= block.size();
        }
        blocks[i] = std::move(block);
    }
    available += std::min(saved, space);
    const auto admit = [&](std::size_t i) {
        if (include[i] || blocks[i].empty() || blocks[i].size() > available) return false;
        include[i] = true;
        available -= blocks[i].size();
        return true;
    };
    for (const auto i : order) admit(i);

    // Preserve every whole body already admitted by the ordinary view.
    // Shorten repeated coordinate labels only if another whole body fits.
    if (context && std::any_of(order.begin(), order.end(), [&](auto i) {
            return !include[i] && !blocks[i].empty();
        })) {
        std::vector<std::string> individual(bodies.size());
        available += short_guide.size() - grouped_guide.size();
        for (const auto i : order) {
            const auto& body = bodies[i];
            if (blocks[i].empty() || body.at("state") != "complete" ||
                body.at("text").get_ref<const std::string&>().find('\n') == std::string::npos) continue;
            auto packed = "TEXT " + std::to_string(i + 1) + "\n" + lines(body, true);
            if (packed.size() >= blocks[i].size()) continue;
            if (include[i]) available += blocks[i].size() - packed.size();
            individual[i] = std::move(blocks[i]);
            blocks[i] = std::move(packed);
        }
        bool added = false;
        for (const auto i : order) if (admit(i)) added = true;
        // Fill the original view first, including its grouped segments.
        // Compressing omissions must never displace an admitted excerpt.
        available += room - space;
        for (const auto i : order) if (admit(i)) added = true;
        // Only the grouped-line format has a shorter guide. Leave
        // individual labels and ordinary single-line responses alone.
        constexpr std::string_view brief =
            "Use bound SOURCE (locator_columns). Join TEXT JSON from Lline+byte, even mid-line. Count newlines. No execution proof. Read gaps.\n";
        constexpr auto saving = grouped_guide.size() + note.size() - brief.size();
        static_assert(brief.size() < grouped_guide.size() + note.size());
        bool compact = false;
        if (std::any_of(individual.begin(), individual.end(), [](const auto& part) { return !part.empty(); })) {
            available += saving;
            for (const auto i : order) if (admit(i)) compact = true;
            if (!compact) available -= saving;
        }
        if (compact) {
            output.replace(guide_at, short_guide.size() + note.size(), brief);
            added = true;
        } else if (added) output.replace(guide_at, short_guide.size(), grouped_guide);
        // Prefer individual line labels for higher priority fragments when
        // there is room. If nothing was gained, restore the original view.
        for (const auto i : order) {
            if (!include[i] || individual[i].empty()) continue;
            const auto cost = individual[i].size() - blocks[i].size();
            if (added && cost > available) continue;
            if (added) available -= cost;
            blocks[i] = std::move(individual[i]);
        }
    }
    for (const auto i : order) {
        if (blocks[i].empty()) continue;
        if (!include[i]) {
            omitted.push_back(i + 1);
            continue;
        }
        output += blocks[i];
        shown.push_back(i + 1);
    }
    std::sort(shown.begin(), shown.end());
    std::sort(omitted.begin(), omitted.end());
    const Json receipt = {{"sha256", digest(output)}, {"payload_bytes", output.size()}, {"shown", shown},
        {"omitted_for_view_budget", omitted},
        {"all_native_bodies_shown", omitted.empty() && upstream == 0},
        {"answer_complete", false}};
    output += "END " + receipt.dump() + "\n";
    require_view(output.size() <= maximum_bytes);
    std::size_t begin = 0;
    while (begin < output.size()) {
        const auto end = output.find('\n', begin);
        require_view(end != std::string::npos && end - begin <= 1900);
        begin = end + 1;
    }
    return {std::move(output), receipt};
}

std::string source_view(const Json& result, std::size_t maximum_bytes) {
    return project_source_view(result, maximum_bytes).text;
}
}
