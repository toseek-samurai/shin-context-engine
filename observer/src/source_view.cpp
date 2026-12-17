#include "source_view.h"
#include "source_read.h"
#include "retrieval_session.h"

#include <algorithm>

namespace shin::observer {
namespace {
void require_view(bool condition) {
    if (!condition) throw Error("source-view-invalid", "Cannot render a complete bounded source view.");
}

std::string inventory_view(const Json& result, std::size_t maximum_bytes) {
    const auto& native = result.at("source_inspection");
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
    require_view(output.size() <= maximum_bytes);
    std::size_t begin = 0;
    while (begin < output.size()) {
        const auto end = output.find('\n', begin);
        require_view(end != std::string::npos && end - begin <= 1900);
        begin = end + 1;
    }
    return output;
}

std::string lines(const Json& body) {
    const auto& text = body.at("text").get_ref<const std::string&>();
    const auto hidden = body.value("redacted_line_ranges", Json::array());
    require_view(hidden.is_array() && (body.at("state") == "redacted") == !hidden.empty());
    struct Marker {
        std::size_t first, last;
        std::string rules;
    };
    std::vector<Marker> markers;
    const auto valid_rules = [](const Json& rules) {
        return rules.is_array() && std::all_of(rules.begin(), rules.end(), [](const Json& value) {
            if (!value.is_string()) return false;
            const auto& code = value.get_ref<const std::string&>();
            return shin::context::source_redaction_rule(code) == code;
        });
    };
    std::string result;
    std::size_t begin = 0, line = body.at("start_line").get<std::size_t>();
    std::size_t previous_end = 0;
    for (const auto& item : hidden) {
        const auto first = item.at("start_line").get<std::size_t>();
        const auto last = item.at("end_line").get<std::size_t>();
        const auto& rules = item.at("rules");
        const auto& copied = item.at("copied_rules");
        require_view(first >= line && first > previous_end && first <= last &&
                     last <= body.at("end_line").get<std::size_t>() &&
                     valid_rules(rules) && valid_rules(copied) && (!rules.empty() || !copied.empty()));
        markers.push_back({first, last, Json{{"rules", rules}, {"copied_rules", copied}}.dump()});
        previous_end = last;
    }
    auto range = markers.begin();
    bool first_segment = true;
    while (begin < text.size()) {
        const auto newline = text.find('\n', begin);
        const auto line_end = newline == std::string::npos ? text.size() : newline + 1;
        auto end = std::min(begin + 256, line_end);
        // Segment long physical lines at UTF8 boundaries; quoted segments retain
        // original line endings, tabs and byte offsets without terminal controls.
        while (end < line_end && (static_cast<unsigned char>(text[end]) & 0xc0U) == 0x80U) --end;
        require_view(end > begin);
        if (range != markers.end() && line >= range->first) {
            const auto& [first, last, rules] = *range;
            require_view(line <= last &&
                std::string_view(text).substr(begin, end - begin).find_first_not_of(" \r\n") == std::string_view::npos);
            if (first_segment && line == first) {
                result += "REDACTED L" + std::to_string(first);
                if (last != first) result += "-L" + std::to_string(last);
                result += " " + rules + "\n";
            }
            if (end == line_end && line == last) ++range;
        }
        result += "L" + std::to_string(line) + "+" + std::to_string(begin) + " " +
                  Json(text.substr(begin, end - begin)).dump() + "\n";
        begin = end;
        first_segment = begin == line_end;
        if (begin == line_end && newline != std::string::npos) ++line;
    }
    require_view(range == markers.end());
    return result;
}
}

SourceViewProjection project_source_view(const Json& result, std::size_t maximum_bytes) {
    require_view(maximum_bytes >= 2048 && maximum_bytes <= 32768 &&
                 result.at("live_source_verified") == true);
    const auto schema = result.at("schema_version").get<std::string>();
    if (schema == "shin.observer-source-inspection.v1") return {inventory_view(result, maximum_bytes), nullptr};
    const bool context = schema == "shin.observer-source-context.v1";
    require_view(context || schema == "shin.observer-source-read.v1");
    const auto& native = result.at(context ? "source_context" : "source_read");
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
    std::vector<std::string> locator_columns = {"path", "start_line", "end_line", "byte_start", "byte_end",
        "range_origin", "source_content_hash", "span_hash", "state", "role", "reason", "source_path", "source_line",
        "target_symbol", "relation_kind"};
    if (context) {
        if (std::any_of(bodies.begin(), bodies.end(), [](const Json& row) { return row.contains("jsx_consumer_files"); }))
            locator_columns.emplace_back("jsx_consumer_files");
        if (evidence.contains("file_coverage")) header["file_coverage"] = evidence.at("file_coverage");
        header["audit_relations"] = evidence.at("relations").size();
        header["body_selection"] = evidence.value("policy", "") == "verified-selected-spans" ?
            "verified-selected-spans" : "intent-then-ranked-fragments-v2";
        header["locator_columns"] = locator_columns;
    }
    std::string output = "SHIN " + header.dump() + "\n";
    output += "Paths belong to this Observer binding. SOURCE gives locators; TEXT gives JSON-quoted source segments.\n";
    if (context) output += "Locator arrays follow locator_columns; null means an absent field.\n";
    output += "L<number>+<body-byte-offset> labels physical source lines. Join decoded JSON segments for exact bytes; fragments may start/end inside a line.\n";
    Json redacted = Json::array();
    for (std::size_t i = 0; i < bodies.size(); ++i)
        if (bodies[i].at("state") != "complete" || !bodies[i].at("text").is_string()) redacted.push_back(i + 1);
    if (!redacted.empty())
        output += "REDACTED gives exact hidden lines and scanner rules. copied_rules identifies exact copies of values flagged elsewhere in the file. Treat marked lines as unavailable when interpreting the fragment.\n";
    output += "Not execution/answer proof. For omitted target_symbol, query that symbol; otherwise inspect/read the returned path.\n";
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto& body = bodies[i];
        Json locator = context ? Json::array() : Json::object();
        for (const auto& key : locator_columns) {
            if (context) locator.push_back(body.contains(key) ? body.at(key) : Json(nullptr));
            else if (body.contains(key)) locator[key] = body.at(key);
        }
        output += "SOURCE " + std::to_string(i + 1) + " " + locator.dump() + "\n";
    }
    for (const auto& omission : evidence.at("omissions")) output += "OMISSION " + omission.dump() + "\n";
    // Bound the receipt from its schema and maximum inventories, not a fixed
    // allowance that can unnecessarily displace an otherwise fitting body.
    Json all_numbers = Json::array();
    for (std::size_t i = 0; i < bodies.size(); ++i) all_numbers.push_back(i + 1);
    const Json largest_receipt = {{"sha256", std::string(64, '0')}, {"payload_bytes", maximum_bytes},
        {"shown", all_numbers}, {"omitted_for_view_budget", Json::array()}, {"redacted", redacted},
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
        // Only change TEXT delivery order. Preserve SOURCE numbering, whole
        // bodies, hidden-line markers and the exact receipt for every omission.
        const auto rank = [&](std::size_t i) {
            const auto& body = bodies[i];
            const auto origin = body.value("range_origin", "");
            if (body.value("role", "") == "related") {
                if (incoming)
                    return origin == "declared-reference-site" ? 0 : 4;
                if (origin == "query-matched-declaration") return 0;
                return body.at("state") == "complete" ? 2 : 4;
            }
            return i == 0 ? 1 : 3;
        };
        std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) { return rank(a) < rank(b); });
    }
    for (const auto i : order) {
        const auto& body = bodies[i];
        if (!body.at("text").is_string() || (body.at("state") != "complete" && body.at("state") != "redacted")) continue;
        const auto block = "TEXT " + std::to_string(i + 1) + "\n" + lines(body);
        if (output.size() + block.size() + receipt_reserve > maximum_bytes) {
            omitted.push_back(i + 1);
            continue;
        }
        output += block;
        shown.push_back(i + 1);
    }
    std::sort(shown.begin(), shown.end());
    std::sort(omitted.begin(), omitted.end());
    const Json receipt = {{"sha256", digest(output)}, {"payload_bytes", output.size()}, {"shown", shown},
        {"omitted_for_view_budget", omitted}, {"redacted", redacted},
        {"all_native_bodies_shown", omitted.empty() && redacted.empty() && upstream == 0},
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
