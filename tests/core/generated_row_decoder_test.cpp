#include "context_internal.h"
#include "generated_row_decoder.h"

#include <iostream>

using namespace shin::context;

namespace {
void expect(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

Json section() {
    return {{"document_id", "doc:fixture"}, {"path", "docs/context.md"},
        {"evidence_kind", "reference-document"}, {"verification_level", "declared"},
        {"heading", "Context"}, {"preview", "SAFE_PREVIEW"},
        {"indexed_text", "Context \xd0\xba\xd0\xbe\xd0\xbd\xd1\x82\xd0\xb5\xd0\xba\xd1\x81\xd1\x82 \xf0\x9f\x8c\x8d"},
        {"indexed_text_omitted_bytes", 0}};
}

void expect_section(const Json& row, bool escaped = false) {
    const auto decoded = decode_generated_section_row(row.dump(-1, ' ', escaped));
    expect(decoded.path == "docs/context.md" &&
           decoded.indexed_text == row.at("indexed_text").get_ref<const std::string&>(),
           "generated row changed source text or path");
}

void rejects_and_recovers(const std::string& input) {
    bool rejected = false;
    try { (void)decode_generated_section_row(input); }
    catch (const CliError& error) {
        expect(error.code() == "index-corrupt", "generated row returned the wrong refusal code");
        rejected = true;
    }
    expect(rejected, "malformed generated row was accepted");
    expect_section(section());
}

void malformed_rows() {
    const std::string valid = section().dump();
    for (const auto& input : {std::string("{}"), valid.substr(0, valid.size() - 2),
                             valid + " trailing", "[" + valid + "]"})
        rejects_and_recovers(input);
    for (const char* field : {"indexed_text", "indexed_text_omitted_bytes", "evidence_kind", "verification_level"}) {
        auto row = section(); row.erase(field);
        rejects_and_recovers(row.dump());
    }
    for (const auto& value : {Json(-1), Json(1.5), Json(true), Json("0"), Json(2147483648LL)}) {
        auto row = section(); row["indexed_text_omitted_bytes"] = value;
        rejects_and_recovers(row.dump());
    }
    for (const char* field : {"evidence_kind", "verification_level"}) {
        auto row = section(); row[field] = "unknown-fixture-kind";
        rejects_and_recovers(row.dump());
    }
    for (const auto& value : {Json(nullptr), Json(12), Json(std::string(kMaxSectionIndexedTextBytes + 1, 'x'))}) {
        auto row = section(); row["indexed_text"] = value;
        rejects_and_recovers(row.dump());
    }
    for (const std::string& bytes : {std::string("\xff", 1), std::string("\xc0\xaf", 2), std::string("\xed\xa0\x80", 3)}) {
        auto row = valid;
        row.replace(row.find("SAFE_PREVIEW"), std::string("SAFE_PREVIEW").size(), bytes);
        rejects_and_recovers(row);
    }
}

void fact_column_order() {
    const std::string line =
        R"({"id":"a","record_type":"cpp-function","path":"src/a.cpp","line":4,"start_line":3,"end_line":9,)"
        R"("status":"active","area":"core","title":"café","summary":"body","source":"source-fact:cpp",)"
        R"("authority_level":"primary","evidence_kind":"implementation-source","verification_level":"source-observed",)"
        R"("identifier_terms":["read","item"],"symbol_name":"readItem","span_hash":"fnv1a64:0123456789abcdef",)"
        R"("range_origin":"syntax","topics":["binding"]})";
    const auto fact = decode_generated_fact_row(line);
    expect(fact.line == 4 && fact.start_line == 3 && fact.end_line == 9 &&
           fact.record_type == "cpp-function" && fact.source == "source-fact:cpp" &&
           fact.symbol_name == "readItem" && fact.topics == std::vector<std::string>{"binding"},
           "ordered fact fields changed");
    // Sorted input, unknown nested values, escaped keys and duplicates
    // must retain the original DOM lookup's first-key semantics.
    const auto changed = [&](std::string_view original, std::string_view replacement) {
        std::string result = line;
        result.replace(result.find(original), original.size(), replacement);
        return result;
    };
    for (const auto& value : {Json::parse(line).dump(-1, ' ', true),
            changed(R"("path")", R"("extra":[{"path":"other"}],"path")"),
            changed(R"("path")", R"("p\u0061th")"),
            changed(R"("line":4)", R"("line":4,"line":0)"),
            changed(R"("id":"a")", R"("id":"a","id":"b")")})
        expect(decode_generated_fact_row(value) == fact, "lookup fallback changed a field");
    const auto omitted = decode_generated_fact_row(changed(R"("symbol_name":"readItem",)", ""));
    expect(omitted.symbol_name.empty() && omitted.span_hash == fact.span_hash && omitted.topics == fact.topics,
           "an absent optional key hid subsequent fields");
    for (const auto& value : {changed(R"("line":4)", R"("line":0,"line":4)"),
            changed(R"("symbol_name":"readItem")", R"("symbol_name":false)"),
            changed(R"("implementation-source")", R"("unknown")"),
            changed(R"("read","item")", R"("read","read")")}) {
        try {
            (void)decode_generated_fact_row(value);
            throw std::runtime_error("invalid ordered fact was accepted");
        } catch (const CliError& error) {
            expect(error.code() == "index-corrupt", "ordered fact refusal changed");
        }
    }
    expect(decode_generated_fact_row(line) == fact, "a failed row leaked its cursor into the next row");
}

void source_fact_bounds() {
    const Json valid{{"id", "fact:fixture"}, {"path", "src/context.cpp"},
        {"evidence_kind", "reference-document"}, {"verification_level", "declared"},
        {"identifier_terms", Json::array({"context"})}, {"line", 1}, {"start_line", 1}, {"end_line", 1}};
    for (const int count : {8, 9, 256}) {
        auto row = valid;
        auto& terms = row.at("identifier_terms");
        for (int i = 1; i < count; ++i) terms.push_back("term-" + std::to_string(i));
        expect(decode_generated_fact_row(row.dump()).identifier_terms.size() == terms.size(),
               "valid identifier list was truncated");
        terms.back() = "context";
        try {
            (void)decode_generated_fact_row(row.dump());
            throw std::runtime_error("non-adjacent duplicate identifier accepted");
        } catch (const CliError& error) {
            expect(error.code() == "index-corrupt", "wrong duplicate identifier refusal");
        }
    }
    // A slot collision must keep both spellings and still detect the second
    // one as a duplicate on a later probe, regardless of the platform hash.
    std::array<std::string, 512> first{};
    for (std::size_t i = 0; i <= first.size(); ++i) {
        auto term = "item-" + std::to_string(i);
        auto& prior = first[std::hash<std::string_view>{}(term) % first.size()];
        if (prior.empty()) { prior = term; continue; }
        auto row = valid;
        row["identifier_terms"] = {prior, term};
        expect(decode_generated_fact_row(row.dump()).identifier_terms == std::vector<std::string>{prior, term},
               "hash collision lost or reordered an identifier");
        row["identifier_terms"].push_back(term);
        try {
            (void)decode_generated_fact_row(row.dump());
            throw std::runtime_error("duplicate behind a hash collision accepted");
        } catch (const CliError& error) {
            expect(error.code() == "index-corrupt", "wrong colliding duplicate refusal");
        }
        break;
    }
    auto overflow = Json::array();
    for (int i = 0; i < 257; ++i) overflow.push_back("item-" + std::to_string(i));
    for (const auto& change : {Json{{"identifier_terms", Json::array({"context", "context"})}},
                              Json{{"identifier_terms", overflow}}, Json{{"identifier_terms", Json::array({""})}},
                              Json{{"identifier_terms", Json::array({std::string(129, 'x')})}},
                              Json{{"identifier_terms", Json::array({12})}}, Json{{"line", 0}},
                              Json{{"start_line", 2}}, Json{{"end_line", 0}}}) {
        auto row = valid; row.update(change);
        bool rejected = false;
        try { (void)decode_generated_fact_row(row.dump()); }
        catch (const CliError& error) {
            expect(error.code() == "index-corrupt", "fact bounds returned the wrong refusal code");
            rejected = true;
        }
        expect(rejected, "invalid source fact bounds were accepted");
        expect(decode_generated_fact_row(valid.dump()).path == "src/context.cpp", "fact parser did not recover");
    }
}
}  // namespace

int main() {
    try {
        expect_section(section());
        expect_section(section(), true);
        malformed_rows();
        fact_column_order();
        source_fact_bounds();
        Json method{{"path", "reader.ts"}, {"line", 8}, {"kind", "source-call"}, {"text", "flush"},
                    {"target", "flush"}, {"status", "resolved"}, {"resolved_path", "sink.ts"},
                    {"target_range_origin", "syntax-declaration"}, {"target_start_line", 2},
                    {"target_end_line", 3}, {"target_class", "Sink"}};
        expect(decode_generated_link_row(method.dump()).target_class == "Sink", "method owner missing");
        auto inherited = method;
        inherited["call_resolution"] = "inherited";
        expect(decode_generated_link_row(inherited.dump()).call_resolution == CallResolution::inherited,
               "inherited method provenance missing");
        auto assigned = method;
        assigned.erase("target_class");
        assigned["call_resolution"] = "assigned-function";
        expect(decode_generated_link_row(assigned.dump()).call_resolution == CallResolution::assigned,
               "replacement provenance missing");
        assigned["call_resolution"] = "super";
        bool missing_class = false;
        try { (void)decode_generated_link_row(assigned.dump()); }
        catch (const CliError& error) { missing_class = error.code() == "index-corrupt"; }
        expect(missing_class, "super requires a declaring class");
        for (const auto& patch : {Json{{"call_resolution", "assigned-function"}}, Json{{"call_resolution", "guess"}},
                                 Json{{"target_class", "invalid.name"}}, Json{{"target_class", ""}},
                                 Json{{"target_class", std::string(129, 'X')}}, Json{{"kind", "source-construct"}}}) {
            auto invalid = method;
            invalid.update(patch);
            bool rejected = false;
            try { (void)decode_generated_link_row(invalid.dump()); }
            catch (const CliError& error) { rejected = error.code() == "index-corrupt"; }
            expect(rejected, "invalid method identity was accepted");
        }
        auto large = section();
        large["ignored_payload"] = std::string(5U * 1024U * 1024U, 'x');
        for (int cycle = 0; cycle < 3; ++cycle) {
            expect_section(large);
            expect_section(section());
            expect_section(section(), true);
        }
        std::cout << "Generated JSONL: UTF-8, escapes, corrupt input, provenance, bounds and parser recovery passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
