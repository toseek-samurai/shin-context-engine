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

void compact_source_rows() {
    const auto rejects = [](auto decode, const auto& text) {
        try { (void)decode(text); }
        catch (const CliError& error) {
            expect(error.code() == "index-corrupt", "unexpected compact row diagnostic");
            return;
        }
        throw std::runtime_error("accepted damaged compact evidence");
    };
    FactRow fact;
    fact.id = "source-0123456789abcdef";
    fact.path = "src/é/widget.cpp";
    fact.record_type = "cpp-member-function";
    fact.line = fact.start_line = 23;
    fact.end_line = 27;
    fact.status = "active";
    fact.authority_level = "source-fact";
    fact.area = "ui";
    fact.source = "source-fact:cpp";
    fact.evidence_kind = "implementation-source";
    fact.verification_level = "source-observed";
    fact.range_origin = "syntax";
    fact.symbol_name = "draw";
    fact.title = "cpp member-function draw";
    fact.summary = "quote \" and\nline";
    fact.identifier_terms = {"draw", "widget"};
    fact.topics = {"render", "ui"};
    fact.span_hash = "fnv1a64:0123456789abcdef";
    const auto encode = [](const FactRow& row) {
        std::ostringstream out;
        expect(write_compact_fact(out, row), "eligible fact not encoded");
        const auto text = out.str();
        expect(std::count(text.begin(), text.end(), '\n') == 1 && text.back() == '\n' &&
               decode_generated_fact_row(text) == row &&
               decode_generated_fact_row(Json::parse(text).dump()) == row, "compact fact round trip");
        return Json::parse(text);
    };
    const auto packed = encode(fact);
    expect(packed.at("f1").at(11).is_null(), "source title repeated");
    auto alternate = fact;
    alternate.status = "observed";
    alternate.authority_level = "source-of-truth";
    alternate.evidence_kind = "test-source";
    alternate.title = "Custom title";
    alternate.symbol_name.clear();
    for (const auto* origin : {"syntax", "syntax-header", "lexical", "lexical-window", "payload-file"}) {
        alternate.range_origin = origin;
        expect(encode(alternate).at("f1").at(11) == alternate.title, "literal title lost");
    }
    const auto fallback = [&](auto change) {
        auto row = fact; change(row);
        std::ostringstream out;
        expect(!write_compact_fact(out, row) && out.str().empty(), "lossy compact fact or partial output");
    };
    fallback([](auto& row) { --row.start_line; });
    fallback([](auto& row) { row.authority_level = "primary"; });
    fallback([](auto& row) { row.source = "source-fact:c"; });
    fallback([](auto& row) { row.verification_level = "declared"; });
    fallback([](auto& row) { row.evidence_kind = "reference-document"; });
    fallback([](auto& row) { row.span_hash.clear(); });
    fallback([](auto& row) { row.record_type = "unclassified"; });
    for (const auto& [index, bad] : std::vector<std::pair<int, Json>>{
        {0, 0}, {0, true}, {0, 1.5}, {1, 22}, {1, 2147483648LL}, {2, 0}, {3, nullptr}, {4, ""},
        {5, Json::array({"same", "same"})}, {5, Json::array({std::string(129, 'x')})},
        {5, std::vector<std::string>(257, "x")}, {6, Json::array({true})}, {7, "X123456789abcdef"},
        {8, -1}, {8, 5}, {9, 2}, {10, 2}, {11, false}}) {
        auto row = packed;
        row["f1"][index] = bad;
        rejects(decode_generated_fact_row, row.dump());
    }
    auto extra = packed;
    extra["title"] = "contradictory";
    rejects(decode_generated_fact_row, extra.dump());
    auto short_row = packed;
    short_row["f1"].erase(1);
    rejects(decode_generated_fact_row, short_row.dump());
    expect(decode_generated_fact_row(packed.dump()) == fact, "compact fact error poisoned parser");

    LinkRow link;
    link.path = "lib/queue.ts"; link.line = 33; link.kind = "source-call";
    link.target = link.text = "start"; link.status = "resolved"; link.resolved_path = link.path;
    const auto render = [](const LinkRow& row) {
        std::ostringstream out;
        expect(write_compact_link(out, row), "eligible edge not encoded");
        const auto encoded = out.str();
        const auto decoded = decode_generated_link_row(encoded);
        const auto fields = [](const LinkRow& e) {
            return std::tie(e.path, e.kind, e.text, e.target, e.status, e.resolved_path, e.line, e.target_start_line,
                            e.target_end_line, e.target_range_origin, e.source_symbol, e.source_start_line,
                            e.resolution_reason, e.target_class, e.call_resolution);
        };
        expect(fields(decoded) == fields(row), "compact edge changed an endpoint or provenance");
        return Json::parse(encoded);
    };
    expect(render(link).at("l1") == Json::array({nullptr}), "same-file link duplicated its owner");
    link.resolved_path = "lib/worker.ts"; link.target_start_line = 11; link.target_end_line = 16;
    link.target_range_origin = "syntax-declaration"; link.source_symbol = "schedule"; link.source_start_line = 30;
    link.target_class = "Worker"; link.call_resolution = CallResolution::inherited;
    const auto edge = render(link);
    for (const auto& [index, bad] : std::vector<std::pair<int, Json>>{
        {0, ""}, {1, 0}, {2, 9}, {3, "guess"}, {4, ""}, {5, 34}, {6, "bad.class"}, {6, ""},
        {7, "unknown"}, {7, "assigned-function"}}) {
        auto row = edge;
        row["l1"][index] = bad;
        rejects(decode_generated_link_row, row.dump());
    }
    for (const auto& patch : {Json{{"status", "unresolved"}}, Json{{"kind", "markdown-link"}},
                              Json{{"line", -1}}, Json{{"target", 1}}, Json{{"l1", Json::array({nullptr, 1})}}}) {
        auto row = edge; row.update(patch);
        rejects(decode_generated_link_row, row.dump());
    }
    link.target_class.clear();
    link.call_resolution = CallResolution::assigned;
    render(link);
    link.text = "a different visible label";
    std::ostringstream untouched;
    expect(!write_compact_link(untouched, link) && untouched.str().empty(), "lost display text");
    link.text = link.target; link.status = "ambiguous";
    expect(!write_compact_link(untouched, link) && untouched.str().empty(), "invented resolved edge");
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
        compact_source_rows();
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
