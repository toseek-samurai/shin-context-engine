#include "generated_row_decoder.h"

#include "context_internal.h"
#include "simdjson/simdjson.h"
#include "source_relations.h"

namespace shin::context {
namespace {

constexpr std::size_t kMaxFactIdentifiers = 256;
constexpr std::size_t kMaximumRetainedParserCapacity = 4U * 1024U * 1024U;

class GeneratedRowDocument {
public:
    GeneratedRowDocument(std::string_view line, std::string_view label)
        : input_(line) {
        if (line.size() > kMaximumRetainedParserCapacity) {
            oversized_parser_ = std::make_unique<simdjson::dom::parser>();
        }
        simdjson::error_code error = parser().parse(input_).get(document_);
        if (!error) {
            error = document_.get(object_);
        }
        if (error) {
            throw_index_error(
                "index-corrupt",
                "Generated index row is not a valid JSON object in " +
                    std::string(label) + ": " + simdjson::error_message(error));
        }
    }

    const simdjson::dom::object& object() const noexcept { return object_; }

private:
    simdjson::dom::parser& parser() {
        if (oversized_parser_) {
            return *oversized_parser_;
        }
        thread_local simdjson::dom::parser retained_parser;
        return retained_parser;
    }

    simdjson::padded_string input_;
    std::unique_ptr<simdjson::dom::parser> oversized_parser_;
    simdjson::dom::element document_;
    simdjson::dom::object object_;
};

std::optional<simdjson::dom::element> row_field(const simdjson::dom::object& object,
                                                 std::string_view key) {
    simdjson::dom::element value;
    if (object.at_key(key).get(value)) {
        return std::nullopt;
    }
    return value;
}

// Read the writer's unique keys in order. Never skip past an unexpected
// member: on an omitted, reordered, extra or duplicate key, the original
// lookup from the beginning remains authoritative for the rest of the row.
struct FactCursor {
    const simdjson::dom::object& object;
    simdjson::dom::object::iterator next = object.begin();
    simdjson::dom::object::iterator end = object.end();
};

std::optional<simdjson::dom::element> row_field(FactCursor& cursor, std::string_view key) {
    if (cursor.next != cursor.end && cursor.next.key() == key) {
        const auto value = cursor.next.value();
        ++cursor.next;
        return value;
    }
    cursor.next = cursor.end;
    return row_field(cursor.object, key);
}

std::string row_string(auto& object, std::string_view key) {
    const std::optional<simdjson::dom::element> value = row_field(object, key);
    std::string_view text;
    if (!value.has_value() || value->get(text)) {
        return {};
    }
    return std::string(text);
}

std::string optional_source_string(auto& object, std::string_view key) {
    const auto value = row_field(object, key);
    if (!value) return {};
    std::string_view text;
    if (value->get(text)) {
        throw_index_error("index-corrupt", "Generated source span field must be a string: " + std::string(key));
    }
    return std::string(text);
}

template <typename Validator>
std::string required_enum_string(auto& object,
                                 std::string_view key,
                                 std::string_view store,
                                 Validator&& validator) {
    const std::optional<simdjson::dom::element> value = row_field(object, key);
    std::string_view text;
    if (!value.has_value() || value->get(text) || !validator(text)) {
        throw_index_error(
            "index-corrupt",
            "Generated " + std::string(store) + " row has a missing, non-string, or unknown " +
                std::string(key) + ".");
    }
    return std::string(text);
}

std::string required_evidence_kind(auto& object,
                                   std::string_view store) {
    return required_enum_string(object, "evidence_kind", store, evidence_kind_valid);
}

std::string required_verification_level(auto& object,
                                        std::string_view store) {
    return required_enum_string(object, "verification_level", store,
                                verification_level_valid);
}

int row_integer(auto& object,
                std::string_view key,
                int fallback) {
    const std::optional<simdjson::dom::element> value = row_field(object, key);
    if (!value.has_value()) {
        return fallback;
    }
    std::int64_t signed_value = 0;
    if (!value->get(signed_value)) {
        if (signed_value >= std::numeric_limits<int>::min() &&
            signed_value <= std::numeric_limits<int>::max()) {
            return static_cast<int>(signed_value);
        }
        return fallback;
    }
    std::uint64_t unsigned_value = 0;
    if (!value->get(unsigned_value) &&
        unsigned_value <= static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
        return static_cast<int>(unsigned_value);
    }
    return fallback;
}

std::vector<std::string> row_string_array(auto& object,
                                          std::string_view key) {
    const std::optional<simdjson::dom::element> value = row_field(object, key);
    simdjson::dom::array array;
    if (!value.has_value() || value->get(array)) {
        return {};
    }
    std::vector<std::string> strings;
    strings.reserve(std::min<std::size_t>(array.size(), 256));
    for (simdjson::dom::element item : array) {
        std::string_view text;
        if (!item.get(text)) {
            strings.emplace_back(text);
        }
    }
    return strings;
}

std::vector<std::string> required_string_array(auto& object,
                                               std::string_view key,
                                               std::string_view store) {
    const std::optional<simdjson::dom::element> value = row_field(object, key);
    simdjson::dom::array array;
    if (!value.has_value() || value->get(array)) {
        throw_index_error("index-corrupt",
                          "Generated " + std::string(store) + " row has a missing or non-array " +
                              std::string(key) + ".");
    }
    std::vector<std::string> strings;
    strings.reserve(std::min<std::size_t>(array.size(), 256));
    for (simdjson::dom::element item : array) {
        std::string_view text;
        if (item.get(text)) {
            throw_index_error("index-corrupt",
                              "Generated " + std::string(store) + " row has a non-string " +
                                  std::string(key) + " entry.");
        }
        strings.emplace_back(text);
    }
    return strings;
}

void validate_identifiers(const std::vector<std::string>& terms, std::string_view store) {
    if (terms.size() > kMaxFactIdentifiers) {
        throw_index_error("index-corrupt",
                          "Generated " + std::string(store) +
                              " row exceeds the identifier term limit.");
    }
    // Store one-based positions into the already owned array. The validated
    // bound keeps at least half the slots empty, even on hash collisions.
    std::array<std::uint16_t, 2 * kMaxFactIdentifiers> seen{};
    const auto insert = [&](std::size_t i) {
        const auto& term = terms[i];
        auto slot = std::hash<std::string_view>{}(term) % seen.size();
        while (seen[slot] && terms[seen[slot] - 1] != term)
            slot = (slot + 1) % seen.size();
        if (seen[slot]) return false;
        seen[slot] = static_cast<std::uint16_t>(i + 1);
        return true;
    };
    for (std::size_t i = 0; i < terms.size(); ++i) {
        if (terms[i].empty() || terms[i].size() > 128 || !insert(i))
            throw_index_error("index-corrupt",
                              "Generated " + std::string(store) +
                                  " row has an invalid or duplicate identifier term.");
    }
}

// These ordinals are part of the source row format, independent of C++
// enumeration order. A row that cannot be expressed exactly stays named.
constexpr std::array<std::string_view, 5> origins{
    "syntax", "syntax-header", "lexical", "lexical-window", "payload-file"};
constexpr std::string_view source_prefix = "source-fact:";
constexpr std::array<std::string_view, 2> source_evidence{"implementation-source", "test-source"};
constexpr std::array<std::pair<std::string_view, std::string_view>, 2> policies{{
    {"active", "source-fact"}, {"observed", "source-of-truth"}}};

bool valid_span(std::string_view hash) {
    return hash.size() == 24 && hash.starts_with("fnv1a64:") &&
        std::all_of(hash.begin() + 8, hash.end(), [](unsigned char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
}

std::string_view language_of(std::string_view type) {
    const auto dash = type.find('-');
    return dash == type.npos || dash + 1 == type.size() ? std::string_view{} : type.substr(0, dash);
}

std::string source_title(const FactRow& row, std::string_view language) {
    std::string title;
    title.reserve(row.record_type.size() + row.symbol_name.size() + 1);
    title.append(language).push_back(' ');
    title.append(row.record_type, language.size() + 1).push_back(' ');
    title += row.symbol_name;
    return title;
}

[[noreturn]] void invalid_compact() {
    throw_index_error("index-corrupt", "Invalid compact source evidence row.");
}

std::string compact_string(simdjson::dom::element value) {
    std::string_view text;
    if (value.get(text)) invalid_compact();
    return std::string(text);
}

int compact_integer(simdjson::dom::element value) {
    std::int64_t n;
    if (value.get(n) || n < 0 || n > std::numeric_limits<int>::max()) invalid_compact();
    return static_cast<int>(n);
}

const auto& compact_choice(const auto& table, simdjson::dom::element value) {
    const auto code = static_cast<std::size_t>(compact_integer(value));
    if (code >= table.size()) invalid_compact();
    return table[code];
}

std::vector<std::string> compact_strings(simdjson::dom::element value, bool identifiers) {
    simdjson::dom::array items;
    if (value.get(items) || (identifiers && items.size() > kMaxFactIdentifiers)) invalid_compact();
    std::vector<std::string> result;
    result.reserve(std::min<std::size_t>(items.size(), 256));
    for (const auto item : items) result.push_back(compact_string(item));
    return result;
}

FactRow compact_fact(const simdjson::dom::object& object, simdjson::dom::element payload) {
    simdjson::dom::array fields;
    if (object.size() != 4 || payload.get(fields) || fields.size() != 12) invalid_compact();
    FactRow row;
    row.id = row_string(object, "id");
    row.record_type = row_string(object, "record_type");
    row.path = row_string(object, "path");
    const auto language = language_of(row.record_type);
    if (row.id.empty() || row.path.empty() || language.empty()) invalid_compact();
    auto at = fields.begin();
    const auto take = [&] { auto value = *at; ++at; return value; };
    row.line = row.start_line = compact_integer(take());
    row.end_line = compact_integer(take());
    row.area = compact_string(take());
    row.summary = compact_string(take());
    row.symbol_name = compact_string(take());
    row.identifier_terms = compact_strings(take(), true);
    row.topics = compact_strings(take(), false);
    row.span_hash = "fnv1a64:" + compact_string(take());
    row.range_origin = compact_choice(origins, take());
    row.evidence_kind = compact_choice(source_evidence, take());
    const auto& policy = compact_choice(policies, take());
    row.status = policy.first;
    row.authority_level = policy.second;
    row.source = source_prefix;
    row.source += language;
    row.verification_level = "source-observed";
    const auto title = take();
    if (title.is_null() && row.symbol_name.empty()) invalid_compact();
    row.title = title.is_null() ? source_title(row, language) : compact_string(title);
    if (row.line < 1 || row.end_line < row.line || !valid_span(row.span_hash)) invalid_compact();
    validate_identifiers(row.identifier_terms, "facts.jsonl");
    return row;
}

FactRow decode_common_fact(const simdjson::dom::object& fields, std::string_view store) {
    FactCursor object{fields};
    const bool fact = store == "facts.jsonl";
    FactRow row;
    row.id = row_string(object, "id");
    if (fact) row.record_type = row_string(object, "record_type");
    row.path = row_string(object, "path");
    row.line = row_integer(object, "line", 1);
    row.start_line = row_integer(object, "start_line", row.line);
    row.end_line = row_integer(object, "end_line", row.start_line);
    row.status = row_string(object, "status");
    row.area = row_string(object, "area");
    row.title = row_string(object, "title");
    row.summary = row_string(object, "summary");
    if (fact) row.source = row_string(object, "source");
    row.authority_level = row_string(object, "authority_level");
    row.evidence_kind = required_evidence_kind(object, store);
    row.verification_level = required_verification_level(object, store);
    if (row.line < 1 || row.start_line < 1 || row.end_line < row.start_line ||
        row.line < row.start_line || row.line > row.end_line) {
        throw_index_error("index-corrupt",
                          "Generated " + std::string(store) + " row has an invalid source range.");
    }
    row.identifier_terms = required_string_array(object, "identifier_terms", store);
    row.symbol_name = optional_source_string(object, "symbol_name");
    row.span_hash = optional_source_string(object, "span_hash");
    row.range_origin = optional_source_string(object, "range_origin");
    row.topics = row_string_array(object, "topics");
    if ((!row.span_hash.empty() && !valid_span(row.span_hash)) ||
        (!row.range_origin.empty() && std::find(origins.begin(), origins.end(), row.range_origin) == origins.end())) {
        throw_index_error("index-corrupt", "Generated source span provenance is invalid.");
    }
    validate_identifiers(row.identifier_terms, store);
    return row;
}

}  // namespace

bool write_compact_fact(std::ostream& out, const FactRow& row) {
    const auto language = language_of(row.record_type);
    if (language.empty() || row.id.empty() || row.path.empty() || row.line != row.start_line ||
        row.verification_level != "source-observed" || !row.source.starts_with(source_prefix) ||
        std::string_view(row.source).substr(source_prefix.size()) != language || !valid_span(row.span_hash)) return false;
    const auto origin = std::find(origins.begin(), origins.end(), row.range_origin);
    const auto evidence = std::find(source_evidence.begin(), source_evidence.end(), row.evidence_kind);
    const auto policy = std::find(policies.begin(), policies.end(),
        std::pair<std::string_view, std::string_view>{row.status, row.authority_level});
    if (origin == origins.end() || evidence == source_evidence.end() || policy == policies.end()) return false;
    out << "{\"id\":" << json_string(row.id)
        << ",\"record_type\":" << json_string(row.record_type)
        << ",\"path\":" << json_string(row.path)
        << ",\"f1\":[" << row.line << ',' << row.end_line << ',' << json_string(row.area)
        << ',' << json_string(row.summary) << ',' << json_string(row.symbol_name)
        << ',' << json_string_array(row.identifier_terms) << ',' << json_string_array(row.topics)
        << ",\"" << std::string_view(row.span_hash).substr(8) << "\","
        << (origin - origins.begin()) << ',' << (evidence - source_evidence.begin()) << ','
        << (policy - policies.begin()) << ',';
    if (!row.symbol_name.empty() && row.title == source_title(row, language)) out << "null";
    else out << json_string(row.title);
    out << "]}\n";
    return true;
}

bool write_compact_link(std::ostream& out, const LinkRow& row) {
    if (!source_relation_kind(row.kind) || row.status != "resolved" || row.text != row.target ||
        row.path.empty() || row.resolved_path.empty() || !row.resolution_reason.empty()) return false;
    if (!row.target_start_line && (row.target_end_line || !row.target_range_origin.empty() ||
        !row.target_class.empty() || row.call_resolution != CallResolution::direct ||
        !row.source_symbol.empty() || row.source_start_line)) return false;
    out << "{\"path\":" << json_string(row.path) << ",\"line\":" << row.line
        << ",\"kind\":" << json_string(row.kind) << ",\"target\":" << json_string(row.target)
        << ",\"l1\":[";
    if (row.path == row.resolved_path) out << "null";
    else out << json_string(row.resolved_path);
    if (row.target_start_line) {
        out << ',' << row.target_start_line << ',' << row.target_end_line << ','
            << json_string(row.target_range_origin) << ',' << json_string(row.source_symbol)
            << ',' << row.source_start_line << ',' << json_string(row.target_class)
            << ',' << json_string(std::string(call_resolution_name(row.call_resolution)));
    }
    out << "]}\n";
    return true;
}

SectionRow decode_generated_section_row(std::string_view line) {
    const GeneratedRowDocument document(line, "sections.jsonl");
    const simdjson::dom::object& object = document.object();
    SectionRow row;
    row.document_id = row_string(object, "document_id");
    row.path = row_string(object, "path");
    row.status = row_string(object, "status");
    row.authority_level = row_string(object, "authority_level");
    row.evidence_kind = required_evidence_kind(object, "sections.jsonl");
    row.verification_level = required_verification_level(object, "sections.jsonl");
    row.heading = row_string(object, "heading");
    row.anchor = row_string(object, "anchor");
    row.preview = row_string(object, "preview");
    row.indexed_text = required_enum_string(object, "indexed_text", "section",
        [](std::string_view) { return true; });
    row.indexed_text_omitted_bytes = row_integer(object, "indexed_text_omitted_bytes", -1);
    if (row.indexed_text.size() > kMaxSectionIndexedTextBytes || row.indexed_text_omitted_bytes < 0) {
        throw_index_error("index-corrupt", "Invalid indexed section text bounds.");
    }
    row.topics = row_string_array(object, "topics");
    row.line = row_integer(object, "line", 1);
    row.level = row_integer(object, "level", 1);
    row.start_line = row_integer(object, "start_line", row.line);
    row.end_line = row_integer(object, "end_line", row.start_line);
    row.chunk_index = row_integer(object, "chunk_index", 0);
    row.row_type = row_string(object, "row_type");
    if (row.row_type.empty()) {
        row.row_type = "section";
    }
    return row;
}

SourceDoc decode_generated_document_row(std::string_view line) {
    const GeneratedRowDocument document(line, "documents.jsonl");
    const simdjson::dom::object& object = document.object();
    SourceDoc row;
    row.id = row_string(object, "id");
    row.path = row_string(object, "path");
    row.kind = row_string(object, "kind");
    row.doc_type = row_string(object, "doc_type");
    row.area = row_string(object, "area");
    row.status = row_string(object, "status");
    row.evidence_kind = required_evidence_kind(object, "documents.jsonl");
    row.verification_level = required_verification_level(object, "documents.jsonl");
    row.title = row_string(object, "title");
    row.summary = row_string(object, "summary");
    row.content_hash = row_string(object, "content_hash");
    row.topics = row_string_array(object, "topics");
    row.byte_count = row_integer(object, "bytes", 0);
    row.line_count = row_integer(object, "line_count", 0);
    row.heading_count = row_integer(object, "heading_count", 0);
    return row;
}

LinkRow decode_generated_link_row(std::string_view line) {
    const GeneratedRowDocument document(line, "links.jsonl");
    const auto& object = document.object();
    LinkRow row;
    row.path = row_string(object, "path");
    row.kind = row_string(object, "kind");
    bool range, owner, receiver, resolution, diagnostic;
    std::string dispatch;
    if (const auto payload = row_field(object, "l1")) {
        simdjson::dom::array fields;
        if (object.size() != 5 || row.path.empty() || !source_relation_kind(row.kind) ||
            payload->get(fields) || (fields.size() != 1 && fields.size() != 8)) invalid_compact();
        const auto target = row_field(object, "target");
        const auto number = row_field(object, "line");
        if (!target || !number) invalid_compact();
        row.line = compact_integer(*number);
        row.text = row.target = compact_string(*target);
        row.status = "resolved";
        auto at = fields.begin();
        const auto take = [&] { auto value = *at; ++at; return value; };
        const auto path = take();
        row.resolved_path = path.is_null() ? row.path : compact_string(path);
        if (!row.line || row.resolved_path.empty()) invalid_compact();
        range = fields.size() == 8;
        if (range) {
            row.target_start_line = compact_integer(take());
            row.target_end_line = compact_integer(take());
            row.target_range_origin = compact_string(take());
            row.source_symbol = compact_string(take());
            row.source_start_line = compact_integer(take());
            row.target_class = compact_string(take());
            dispatch = compact_string(take());
        }
        owner = !row.source_symbol.empty() || row.source_start_line;
        receiver = !row.target_class.empty();
        resolution = !dispatch.empty();
        diagnostic = false;
    } else {
        row.text = row_string(object, "text");
        row.target = row_string(object, "target");
        row.status = row_string(object, "status");
        row.resolved_path = row_string(object, "resolved_path");
        row.line = row_integer(object, "line", 1);
        range = row_field(object, "target_start_line") || row_field(object, "target_end_line") ||
                row_field(object, "target_range_origin");
        if (range) {
            row.target_start_line = row_integer(object, "target_start_line", 0);
            row.target_end_line = row_integer(object, "target_end_line", 0);
            row.target_range_origin = optional_source_string(object, "target_range_origin");
        }
        receiver = row_field(object, "target_class").has_value();
        if (receiver) row.target_class = row_string(object, "target_class");
        resolution = row_field(object, "call_resolution").has_value();
        if (resolution) dispatch = row_string(object, "call_resolution");
        owner = row_field(object, "source_symbol") || row_field(object, "source_start_line");
        if (owner) {
            row.source_symbol = row_string(object, "source_symbol");
            row.source_start_line = row_integer(object, "source_start_line", 0);
        }
        diagnostic = row_field(object, "resolution_reason").has_value();
        if (diagnostic) row.resolution_reason = row_string(object, "resolution_reason");
    }
    // Both representations must prove the same target and caller invariants.
    if (range) {
        if (row.target_start_line < 1 || row.target_end_line < row.target_start_line ||
            (row.target_range_origin != "rsx-opening-tag" && row.target_range_origin != "syntax-declaration") ||
            row.status != "resolved" || row.resolved_path.empty() ||
            !named_source_relation_kind(row.kind)) {
            throw_index_error("index-corrupt", "Generated source relation has an invalid target range.");
        }
    }
    if (receiver) {
        if ((row.kind != "source-call" && row.kind != "source-deferred-call") ||
            row.target_range_origin != "syntax-declaration" ||
            row.target_class.empty() || row.target_class.size() > 128 ||
            std::any_of(row.target_class.begin(), row.target_class.end(), [](unsigned char c) {
                return c < 128 && !is_ascii_alnum(c) && c != '_' && c != '$';
            }))
            throw_index_error("index-corrupt", "Generated source relation has an invalid target class.");
    }
    if (resolution) {
        const auto& name = dispatch;
        const auto it = std::find(call_resolution_names.begin() + 1, call_resolution_names.end(), name);
        if (it == call_resolution_names.end() ||
            (row.kind != "source-call" && !(row.kind == "source-deferred-call" && name == "declared-receiver")) ||
            row.target_range_origin != "syntax-declaration" ||
            ((name == "assigned-function") != row.target_class.empty()))
            throw_index_error("index-corrupt", "Generated source relation has invalid call provenance.");
        row.call_resolution = static_cast<CallResolution>(it - call_resolution_names.begin());
    }
    if (owner) {
        if (!script_site_kind(row.kind) || row.target_start_line < 1 || row.source_start_line < 1 ||
            row.source_start_line > row.line || row.source_symbol.empty() || row.source_symbol.size() > 128 ||
            std::any_of(row.source_symbol.begin(), row.source_symbol.end(), [](unsigned char c) {
                return c < 128 && !is_ascii_alnum(c) && c != '_' && c != '$';
            }))
            throw_index_error("index-corrupt", "Generated source relation has an invalid lexical owner.");
    }
    if (diagnostic) {
        const auto& reason = row.resolution_reason;
        if (!script_site_kind(row.kind) || !row.resolved_path.empty() || row.status != "unresolved" ||
            (reason != "ambiguous-export" && reason != "partial-module" &&
             reason != "unknown-module" && reason != "export-budget"))
            throw_index_error("index-corrupt", "Generated source relation has an invalid resolution diagnostic.");
    }
    return row;
}

FactRow decode_generated_fact_row(std::string_view line) {
    const GeneratedRowDocument document(line, "facts.jsonl");
    if (const auto fields = row_field(document.object(), "f1")) return compact_fact(document.object(), *fields);
    return decode_common_fact(document.object(), "facts.jsonl");
}

FactRow decode_generated_decision_row(std::string_view line) {
    const GeneratedRowDocument document(line, "decisions.jsonl");
    FactRow row = decode_common_fact(document.object(), "decisions.jsonl");
    row.record_type = "decision";
    row.source = row.path;
    return row;
}

FactRow decode_generated_typed_reference_row(std::string_view line) {
    const GeneratedRowDocument document(line, "typed-reference.jsonl");
    const simdjson::dom::object& object = document.object();
    FactRow row = decode_common_fact(object, "typed-reference.jsonl");
    row.record_type = row_string(object, "type");
    row.source = row.path;
    return row;
}

std::string generated_row_decoder_version() {
    return SIMDJSON_VERSION;
}

std::string generated_row_decoder_implementation() {
    const simdjson::implementation* implementation = simdjson::get_active_implementation();
    return implementation == nullptr ? "unavailable" : std::string(implementation->name());
}

}  // namespace shin::context
