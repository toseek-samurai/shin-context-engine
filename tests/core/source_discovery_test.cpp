#include "source_discovery.h"
#include "source_discovery_fixture.h"
#include "source_glossary.h"
#include "source_terminology.h"
#include "source_passage.h"
#include "source_postings.h"
#include "source_behavior.h"
#include "source_evidence.h"
#include "source_query_terms.h"
#include "source_implementation.h"
#include "source_read.h"
#include "project_files.h"
#include "context_internal.h"
#include "generated_io.h"
#include "generated_snapshot.h"
#include "inspection_analysis.h"
#include "source_cache.h"
#include "source_cache_sqlite.h"
#include "incremental_index.h"
#include "source_context.h"
#include "source_routing.h"
#include "source_relations.h"
#include "script_modules.h"
#include "source_syntax.h"
#include "incremental_sources.h"
#include "generation_admission.h"

#include <bit>
#include <chrono>
#include <future>
#include <iostream>
#include <latch>
#include <tuple>
#ifdef _WIN32
#include "windows_private_acl.h"
#endif

namespace shin::context {
namespace {
using discovery_test::Fixture;
using discovery_test::expect;
using discovery_test::rejected;

void source_capacity_checks(const fs::path& parent) {
    // Extraction and discovery must share the reviewed file-count budget.
    // Empty sources make the >10k boundary independent of row/byte limits.
    Fixture capacity(parent);
    capacity.options.profile.source_fact_max_files = 10001;
    for (int i = 0; i < 10001; ++i)
        capacity.write("src/unit" + std::to_string(i) + ".sql", "");
    capacity.publish();
    const auto indexed = discover_source_candidates(capacity.options, {"unknownCapacityMarker"});
    expect(indexed.at("ok") == true && indexed.at("files") == 10001, "discovery honors source file budget above ten thousand");
}

void check(const fs::path& parent) {
    expect(source_search_projection("SqlRowWindow HTTPServer foo_bar a2B unchanged") ==
           "SqlRowWindow HTTPServer foo_bar a2B unchanged\nSql Row Window HTTP Server a2 B", "identifier projection");
    const std::string unicode = "\xd0\xba\xd0\xbe\xd0\xb4";
    expect(source_search_projection(unicode + " SqlRowWindow") == unicode + " SqlRowWindow\nSql Row Window",
           "raw non-ASCII text preserved");
    SourceFragmentProjection projection("XMLHttp/ReadAPI.cpp");
    expect(projection.project("a2B a2B foo_bar") ==
           "XMLHttp/ReadAPI.cpp\na2B a2B foo_bar\nXML Http Read API a2 B a2 B",
           "path and repeated source terms must retain their order and frequency");
    expect(projection.project("x") == "XMLHttp/ReadAPI.cpp\nx\nXML Http Read API" &&
           projection.project("") == "XMLHttp/ReadAPI.cpp\n\nXML Http Read API",
           "shorter rows must replace all earlier text and identifier suffixes");
    SourceFragmentProjection plain("plain.cpp");
    for (const std::string& value : {unicode + "XMLHttp|aFoo_bBar", std::string("plain"), std::string(1024, 'X'),
                                    std::string("A\0aB", 4), std::string("HTTPServer9ID\nIDs")})
        expect(plain.project(value) == source_search_projection("plain.cpp\n" + value),
               "file projection changed a separator, acronym, or raw byte");
    Fixture f(parent);
    f.write("src/auth.cpp", "// authentication boundary needleExactMarker\nint authorize() { return 1; }\n");
    f.write("src/query.sql", "SELECT uniquePayloadMarker FROM source_table;\n");
    f.write("src/empty.rsx", "");
    expect(observed_link_exists(true, f.options.root, "src") &&
           observed_link_exists(true, f.options.root, "src/auth.cpp") &&
           !observed_link_exists(true, f.options.root, "src/../src/auth.cpp") &&
           !observed_link_exists(true, f.options.root, "src/auth.cpp/child") &&
           !observed_link_exists(true, f.options.root, "missing/file.cpp"), "document link target types");
#ifndef _WIN32
    const auto alias = f.options.root / "alias";
    fs::create_directory_symlink("src", alias);
    expect(!observed_link_exists(true, f.options.root, "alias") &&
           !observed_link_exists(true, f.options.root, "alias/auth.cpp"), "never follow a document link through a symlink");
    fs::remove(alias);
    fs::create_directory(alias);
    expect(observed_link_exists(true, f.options.root, "alias"), "link observations cannot be cached across checks");
    fs::remove(alias);
#endif
    const std::string secret = "sk-" + std::string(64, 'Q');
    f.write("src/secret.cpp", "// privateMarker token = \"" + secret + "\";\n");
    f.publish();
    auto result = discover_source_candidates(f.options, {"needleExactMarker", "uniquePayloadMarker", "nonexistentZZUnique", "\" OR * NOT"});
    expect(result.at("ok") == true && !result.contains("redacted_files") && result.at("files") == 4, "source inventory");
    expect(result.at("results")[0].at("candidates")[0].at("path") == "src/auth.cpp", "source rather than document");
    expect(result.at("results")[1].at("candidates")[0].at("path") == "src/query.sql", "source without extracted declaration");
    expect(result.at("results")[2].at("candidates").empty(), "no lexical evidence means empty");
    expect(result.dump().find(secret) == std::string::npos, "no sensitive body");
    expect(result.at("results")[0].at("answer_complete") == false, "ranking is not answer proof");
    rejected([&] { discover_source_candidates(f.options, {}); });
    rejected([&] { discover_source_candidates(f.options, {std::string(4097, 'x')}); });
    rejected([&] { discover_source_candidates(f.options, {std::string("one\0two", 7)}); });
    std::string many_terms;
    for (int i = 0; i < 65; ++i) many_terms += "word" + std::to_string(i) + " ";
    rejected([&] { discover_source_candidates(f.options, {many_terms}); });
    prepare_freshness_cache(f.options);
    const auto modified = fs::last_write_time(f.options.root / "src/auth.cpp");
    const auto original = read_file(f.options.root / "src/auth.cpp");
    auto different = original;
    different.back() = ' ';
    f.write("src/auth.cpp", different);
    fs::last_write_time(f.options.root / "src/auth.cpp", modified);
    rejected([&] { discover_source_candidates(f.options, {"needleExactMarker"}); });
    f.write("src/auth.cpp", original);
    f.write("src/extra.sql", "SELECT added_file;\n");
    rejected([&] { discover_source_candidates(f.options, {"needleExactMarker"}); });
    fs::remove(f.options.root / "src/extra.sql");
    f.write("src/auth.cpp", "int changed() { return 0; }\n");
    rejected([&] { discover_source_candidates(f.options, {"needleExactMarker"}); });
    f.publish();
    fs::remove(f.options.root / "src/auth.cpp");
    fs::create_symlink("query.sql", f.options.root / "src/auth.cpp");
    rejected([&] { discover_source_candidates(f.options, {"needleExactMarker"}); });

    Fixture capped(parent);
    std::string repeated;
    for (int i = 0; i < 200; ++i) repeated += "SELECT boundedNeedle FROM independent_values;\n";
    for (int i = 0; i < 6; ++i)
        capped.write("src/unit" + std::to_string(i) + ".sql", repeated);
    capped.publish();
    result = discover_source_candidates(capped.options, {"boundedNeedle"});
    expect(result.at("results")[0].at("candidates").size() == 8, "candidate count cap");
    std::map<std::string, int> counts;
    for (const auto& row : result.at("results")[0].at("candidates"))
        expect(++counts[row.at("path").get<std::string>()] <= 2, "per file cap");
    capped.write("src/huge.cpp", std::string(2 * 1024 * 1024 + 1, ' '));
    capped.publish();
    rejected([&] { discover_source_candidates(capped.options, {"boundedNeedle"}); });
    capped.options.profile.source_fact_max_files = 1;
    capped.publish();
    rejected([&] { discover_source_candidates(capped.options, {"boundedNeedle"}); });

    Fixture identifiers(parent);
    identifiers.write("src/window.sql", "SELECT hasOperatorRowWindow, SqlPaginationMode FROM x;\n");
    identifiers.publish();
    const auto split = discover_source_candidates(identifiers.options, {"row window", "pagination", "SqlPaginationMode", "absentNeedle"});
    for (std::size_t i = 0; i < 3; ++i)
        expect(split.at("results")[i].at("candidates")[0].at("path") == "src/window.sql", "natural and exact identifier recall");
    expect(split.at("results")[3].at("candidates").empty(), "no invented lexical evidence");
}

void web_source_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".css", ".scss", ".html", ".htm", ".razor", ".cshtml"};
    const std::string css = "/* Keyboard focus belongs to the search field outline. */\r\n"
        ".lookup-field input:focus-visible { outline: none; }\r\n"
        ".lookup-field:focus-within { border-color: var(--accent); border-width: 2px; }\r\n";
    f.write("src/theme.css", std::string(1100, ' ') + "\r\n" + css);
    f.write("src/theme.scss", "$accent: blue;\n.scss-marker { color: $accent; }\n");
    f.write("src/page.html", "<!-- Static inventory filter -->\n<form class=\"inventory-filter\"><input type=\"search\"></form>\n");
    f.write("src/old.htm", "<main>LegacyMarkupMarker</main>\n");
    f.write("src/Panel.razor", "@page \"/inventory\"\n<!-- Inventory editor template -->\n<EditForm Model=\"entry\"><InputText @bind-Value=\"entry.Title\" /></EditForm>\n");
    f.write("src/Index.cshtml", "@model EditorModel\n<form asp-action=\"Save\">ServerViewMarker</form>\n");
    f.write("src/ignored.txt", "OutsideProfileMarker\n");
    const auto secret = "sk-" + std::string(64, 'Q');
    f.write("src/private.css", "/* cssSafeMarker */\n.cssHiddenMarker { content: \"" + secret + "\"; }\n");
    f.publish();
    const auto result = discover_source_candidates(f.options, {"lookup-field focus-within border-color",
        "Where is the search field focus outline?", "Which rule draws the outline on a focused search field?", "scss-marker", "inventory-filter",
        "LegacyMarkupMarker", "Inventory editor template", "ServerViewMarker", "OutsideProfileMarker", "cssSafeMarker", "cssHiddenMarker"});
    const std::vector<std::string> owners = {"src/theme.css", "src/theme.css", "src/theme.css", "src/theme.scss",
        "src/page.html", "src/old.htm", "src/Panel.razor", "src/Index.cshtml"};
    for (std::size_t i = 0; i < owners.size(); ++i) {
        const auto& candidates = result.at("results")[i].at("candidates");
        expect(!candidates.empty() && candidates[0].at("path") == owners[i], ("web source owner: " + std::to_string(i)).c_str());
        const auto& row = candidates[0];
        const auto content = read_file(f.options.root / owners[i]);
        const auto start = row.at("byte_start").get<std::size_t>();
        const auto end = row.at("byte_end").get<std::size_t>();
        expect(row.at("range_origin") == "bounded-text-fallback" && end > start && end - start <= 1024 &&
            row.at("source_content_hash") == fnv1a64(content) && row.at("span_hash") == fnv1a64(content.substr(start, end - start)),
            "web source byte binding");
        if (i < 3) expect(content.substr(start, end - start).find("border-color") != std::string::npos,
                          "web focus property missing from selected fragment");
    }
    expect(result.at("results")[8].at("candidates").empty(), "profile exclusion bypassed for web text");
    expect(result.at("results")[9].at("candidates")[0].at("path") == "src/private.css" &&
        result.at("results")[10].at("candidates")[0].at("path") == "src/private.css", "CSS values remain searchable");
    const auto& scope = result.at("source_scope");
    expect(scope.at("whole_project_coverage") == false && scope.at("compiler_semantics") == false &&
        scope.at("extensions").size() == 6 && scope.at("omitted_extensions") == 0, "source scope unavailable");
    auto enormous = f.options.profile;
    enormous.source_fact_roots.assign(30, std::string(4000, 'r'));
    enormous.source_fact_extensions.assign(100, ".css");
    const auto bounded = source_discovery_scope(enormous);
    expect(bounded.dump().size() < 4096 && bounded.at("omitted_roots") == 30 &&
        bounded.at("extensions").size() == 64 && bounded.at("omitted_extensions") == 36, "source scope bound");
    f.write("src/theme.css", ".changed { outline: none; }\n");
    rejected([&] { discover_source_candidates(f.options, {"focus"}); });
}

void chunk_score_checks() {
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open BM25 reference");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    register_source_concepts(raw);
    const auto execute = [&](const std::string& sql) {
        expect(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, "prepare BM25 rows");
    };
    for (const bool sparse : {false, true}) {
        execute("CREATE VIRTUAL TABLE chunks USING fts5(body, tokenize='porter unicode61')");
        std::vector<std::int64_t> ids;
        constexpr int rows = 48;
        for (int i = 0; i < rows; ++i) {
            const auto id = sparse ? (std::int64_t{i / 3 + 1} << 40) + i % 3 : i + 1;
            if (sparse) ids.push_back(id);
            std::string text = "playing café ";
            if (i % 4 == 0) text += "red parcel red parcel ";
            for (int j = 0; j <= i; ++j) text += "word" + std::to_string((j * 7 + i) % 19) + " ";
            execute("INSERT INTO chunks(rowid,body) VALUES(" + std::to_string(id) + ",'" + text + "')");
        }
        std::vector<std::uint16_t> lengths(rows);
        SourceTokenCounts counts{ids, lengths};
        {
            sqlite3_stmt* query = nullptr;
            expect(sqlite3_prepare_v2(raw, "SELECT bm25(chunks),shin_chunk_score(chunks,?2) FROM chunks "
                "WHERE chunks MATCH ?1 ORDER BY rowid", -1, &query, nullptr) == SQLITE_OK, "prepare score comparison");
            std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(query, sqlite3_finalize);
            bind_source_token_counts(query, 2, counts);
            const auto compare = [&](const std::string& expression) {
                expect(sqlite3_bind_text(query, 1, expression.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK, "bind MATCH");
                int rc, found = 0;
                while ((rc = sqlite3_step(query)) == SQLITE_ROW) {
                    expect(std::bit_cast<std::uint64_t>(sqlite3_column_double(query, 0)) ==
                           std::bit_cast<std::uint64_t>(sqlite3_column_double(query, 1)),
                           "source score must equal SQLite BM25 bit for bit");
                    ++found;
                }
                expect(rc == SQLITE_DONE && sqlite3_reset(query) == SQLITE_OK, "complete score comparison");
                return found;
            };
            expect(compare("\"red parcel\"") == 12 && lengths.front() == 7 && lengths[1] == 0,
                   "only matching source rows populate the length table");
            expect(compare("nonexistent") == 0, "empty postings must not reuse phrase evidence");
            std::string terms = "played";
            for (int i = 0; i < 32; ++i) {
                expect(compare(terms) == rows, "changing the phrase count must keep every match");
                terms += " OR word" + std::to_string(i % 19);
            }
            expect(compare("cafe OR \"red parcel\"") == rows && compare("\"red parcel\"") == 12,
                   "warm scores retain phrases, stemming and diacritic folding");
            if (sparse) ++ids.front();
            else counts.lengths = counts.lengths.first(rows - 1);
            expect(sqlite3_bind_text(query, 1, "played", -1, SQLITE_STATIC) == SQLITE_OK, "bind invalid row probe");
            int rc;
            do { rc = sqlite3_step(query); } while (rc == SQLITE_ROW);
            expect(rc == SQLITE_CORRUPT, "a missing row must not alias another row's token count");
        }
        execute("DROP TABLE chunks");
    }
}

void posting_window_checks() {
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open posting reference");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    register_source_concepts(raw);
    const auto execute = [&](const std::string& sql) {
        expect(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, "prepare posting rows");
    };
    constexpr std::size_t rows = 321;
    using Term = SourcePostings::Term;
    const auto never = SteadyClock::time_point::max();
    for (bool sparse : {false, true}) {
        execute("CREATE VIRTUAL TABLE chunks USING fts5(body, tokenize='porter unicode61')");
        std::vector<std::int64_t> ids;
        for (std::int64_t i = 0; i < static_cast<std::int64_t>(rows); ++i) {
            const auto id = sparse ? ((i / 17 + 1) << 40) + i % 17 : i + 1;
            if (sparse) ids.push_back(id);
            std::string text = "playing item" + std::to_string(i);
            if (i % 7 == 0) text += " orchard apple apple";
            if (i == 127 || i == 128 || i == 255 || i == 320) text += " comet";
            execute("INSERT INTO chunks(rowid,body) VALUES(" + std::to_string(id) + ",'" + text + "')");
        }
        SourcePostings index;
        std::vector<std::uint16_t> lengths(rows);
        SourceTokenCounts counts{ids, lengths};
        const auto compare = [&](std::initializer_list<Term> keys, int limit) {
            std::string match;
            for (auto term : keys) {
                if (!match.empty()) match += " OR ";
                match += "\"" + std::string(term.spelling) + "\"";
            }
            auto result = index.first_page(raw, counts, keys, limit, never);
            expect(result.has_value(), "eligible terms did not take the posting route");
            sqlite3_stmt* s = nullptr;
            expect(sqlite3_prepare_v2(raw, "SELECT bm25(chunks),rowid FROM chunks WHERE chunks MATCH ?1 "
                "ORDER BY 1,rowid LIMIT ?2", -1, &s, nullptr) == SQLITE_OK, "prepare reference ordering");
            std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(s, sqlite3_finalize);
            expect(sqlite3_bind_text(s, 1, match.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
                   sqlite3_bind_int(s, 2, limit) == SQLITE_OK, "bind reference ordering");
            SourcePostings::Window reference;
            int rc;
            while ((rc = sqlite3_step(s)) == SQLITE_ROW)
                reference.emplace_back(sqlite3_column_double(s, 0), sqlite3_column_int64(s, 1));
            expect(rc == SQLITE_DONE && reference == *result, "ordered postings differ from SQLite BM25");
        };
        constexpr Term play{"plai", "playing"}, apple{"appl", "apple"}, comet{"comet", "comet"};
        compare({play}, 32);
        expect(index.terms() == 1 && index.postings() == rows, "a posting must cover all rows, even beyond the window");
        compare({{"plai", "played"}}, 96);
        compare({{"absent", "absent"}}, 1);
        expect(index.terms() == 1 && index.postings() == rows, "duplicate or absent stems polluted the dictionary");
        compare({apple, play, comet}, 160);
        compare({comet, apple}, 8);
        const std::array terms{play, apple};
        rejected([&] { index.first_page(raw, counts, terms, 32, SteadyClock::time_point{}); },
                 "source-discovery-timeout");
        auto other = lengths;
        rejected([&] { index.first_page(raw, {ids, other}, terms, 32, never); }, "source-discovery-sql");
        const std::array phrase{Term{"apple", "red apple"}};
        expect(!index.first_page(raw, counts, phrase, 8, never), "multi-token spelling needs FTS phrase positions");
        const auto available = index.postings();
        sqlite3_progress_handler(raw, 1, [](void*) { return 1; }, nullptr);
        const std::array interrupted{Term{"orchard", "orchard"}};
        rejected([&] { index.first_page(raw, counts, interrupted, 8, never); }, "source-discovery-timeout");
        sqlite3_progress_handler(raw, 0, nullptr, nullptr);
        expect(index.postings() == available, "interrupted list was published");
        compare({interrupted.front(), apple}, 8);
        for (std::size_t i = 0; i < 275; ++i) {
            const auto name = "item" + std::to_string(i);
            compare({{name, name}, play}, 4);
            expect(index.terms() <= 256 && index.postings() <= rows * index.terms(), "posting cache exceeded its bounds");
        }
        expect(index.terms() < 64, "test did not exercise recycling");
        compare({comet, apple, play}, 96);
        execute("DROP TABLE chunks");
    }
    // This dense worst case must decline before touching SQL or reserving storage.
    SourcePostings dense;
    std::vector<std::uint16_t> lengths(kSourceIndexRows);
    const std::array wide{Term{"one","one"}, Term{"two","two"}, Term{"red","red"}, Term{"ten","ten"}};
    expect(!dense.first_page(raw, {{}, lengths}, wide, 32, never) && !dense.allocated(),
           "over-budget posting scan must go directly to FTS");
}

void lexical_window_checks(const fs::path& parent) {
    Fixture f(parent);
    std::string dense;
    for (int i = 0; i < 3000; ++i) dense += "SELECT codecanchor, codecanchor, codecanchor;\n";
    f.write("src/dense.sql", dense);
    for (int i = 0; i < 6; ++i)
        f.write("src/tail" + std::to_string(i) + ".sql",
                "SELECT codecanchor, title, enabled, label, rank, key, stamp FROM history;\n");
    f.write("src/words.sql", "SELECT café, playing, player FROM history;\n");
    f.publish();
    const auto run = discover_source_candidates(f.options,
        {"codecanchor", "playing", "played playing", "CAFÉ", "cafe", "codecanchor"});
    const auto& queries = run.at("results");
    const auto& rows = queries[0].at("candidates");
    expect(rows.size() == 8 && rows[0].at("path") == "src/dense.sql" && rows[1].at("path") == "src/dense.sql",
           "repeated hits dominate the initial page");
    for (int i = 0; i < 6; ++i)
        expect(rows[i + 2].at("path") == "src/tail" + std::to_string(i) + ".sql",
               "file diversity continues past the first page in rowid order");
    expect(queries[1].at("candidates").size() == 1 &&
           queries[1].at("candidates") == queries[2].at("candidates"),
           "two inflections cannot inflate one stem's BM25 score");
    expect(queries[3].at("candidates").size() == 1 &&
           queries[3].at("candidates") == queries[4].at("candidates"),
           "query tokenizer retains unicode61 case and diacritic behavior");
    expect(rows == queries[5].at("candidates"), "no token or rank state leaks across queries");
}

std::string billing_source() {
    // Put a large operation behind unrelated code. The fixed-size syntax
    // partition may contain only the signature and the first few statements.
    std::string text = "// " + std::string(662, 'x') + "\n";
    text += "bool compare_invoice_rows(int left, int right) {\n";
    for (int i = 0; i < 36; ++i) text += "    if (left < 0) return false;\n";
    return text + "    return left == right;\n}\nint adjacentUnrelatedFunction() { return 100; }\n";
}

void decision_window_checks(const fs::path& parent) {
    Fixture f(parent);
    std::string text = "bool accept_dispatch(int zone, bool stale) {\n"
                       "    if (zone < 0) return false;\n"
                       "    auto candidate = inspect(zone);\n";
    for (int i = 0; i < 38; ++i) text += "    candidate = next_candidate(candidate);\n";
    text += "    // if (candidate.at(\"blocked-region\")) return stale;\n";
    const auto decoy = text.size();
    for (int i = 0; i < 31; ++i) text += "    candidate = update(candidate);\n";
    const auto expected = text.size();
    text += "    if (candidate.at(\"blocked-region\")) return false;\n"
            "    return !stale;\n}\n"
            "bool outside() { return candidate.at(\"blocked-region\"); }\n"
            "bool submit(int zone) { return accept_dispatch(zone, false); }\n";
    f.write("src/shipping.cpp", text);
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    const auto question = "Where does accept_dispatch check blocked-region before dispatch?";
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex index(binding, f.base / "cache");
        const auto result = index.context_at_snapshot(binding, question);
        const auto& bodies = result.at("context").at("bodies");
        const auto detail = std::find_if(bodies.begin(), bodies.end(), [&](const Json& item) {
            return item.at("path") == "src/shipping.cpp" && item.at("byte_start") <= expected &&
                   item.at("byte_end") > expected;
        });
        expect(detail != bodies.end() && detail->at("byte_start") > decoy &&
               detail->at("text").get<std::string>().find("outside()") == std::string::npos,
               "a distant guard wins over a comment or the next function");
        const auto start = detail->at("byte_start").get<std::size_t>();
        const auto stop = detail->at("byte_end").get<std::size_t>();
        const auto bytes = text.substr(start, stop - start);
        expect(bodies.size() <= 12 && bytes.size() <= 1024 &&
               detail->at("text") == bytes && detail->at("span_hash") == fnv1a64(bytes) &&
               detail->at("source_content_hash") == fnv1a64(text), "decision excerpt has exact provenance");
        const auto partial = index.selected_context_at_snapshot(binding, question);
        for (const auto& item : partial.at("context").at("bodies"))
            expect(item.at("role") != "related", "selected-only retrieval cannot expand past verified selections");
    }
}

void decision_owner_checks(const fs::path& parent) {
    Fixture f(parent);
    const std::string path = "src/labels.cpp";
    const std::string lead = "bool Box::clear() { return false; }\n";
    const std::string text = lead +
        "bool Box::apply(int region) {\n"
        "    if (region < 0) return false;\n"
        "    if (label.at(\"internal-use\")) return false;\n"
        "    return true;\n}\n"
        "bool query_rules(int region) {\n"
        "    if (region < 0) return false;\n"
        "    if (one.at(\"daily-rate\")) return true;\n"
        "    if (two.at(\"daily-rate\")) return false;\n"
        "    return true;\n}\n";
    f.write(path, text);
    f.publish();
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open declaration reader");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const std::map<std::string, std::string> sources{{path, fnv1a64(text)}};
    SourceTerminology terms;
    terms.build(db.get(), f.options, sources);
    const auto bodies = Json::array({Json{{"path", path}, {"start_line", 1}, {"end_line", 1},
        {"byte_start", 0}, {"byte_end", lead.size()}, {"text", lead}, {"range_origin", "implementation-window"},
        {"source_content_hash", fnv1a64(text)}}});
    const auto select = [&](std::string_view question) {
        SourcePassageQuery words(db.get(), question, false, false);
        SourcePreference plan{SourceFocus::lexical, {}};
        plan.owner_index = &terms;
        plan.passages = &words;
        const auto site = DecisionSite::select(plan, question, bodies, {}, 1);
        return site ? site->excerpt(f.options, plan, question, bodies, text) : std::nullopt;
    };
    const auto result = select("Where does Box::apply read internal-use?");
    expect(result && result->at("target_symbol") == "apply" && result->at("start_line") == 2 &&
           result->at("end_line") == 6, "qualified request can recover the correct neighboring declaration");
    expect(!select("Where does Crate::apply read internal-use?"), "a different receiver cannot own the same method");
    expect(!select("Where does query_rules check daily-rate?"), "equal decision sites cannot pick an arbitrary winner");
}

void decision_site_checks(const fs::path& parent) {
    const std::string nested =
        "bool dispatch(Job job) {\n"
        "    auto retry = [&] { if (job.retry) return false; return true; };\n"
        "    if (job.limit > 0 &&\n"
        "        job.count >= job.limit) { /* reason */ throw Failure(\"queue full\"); }\n"
        "    return retry();\n}\n";
    const auto guards = declaration_guards(nested, "src/dispatch.cpp");
    expect(guards.size() == 1 && nested.substr(guards[0].begin, guards[0].end - guards[0].begin)
               .find("job.count >= job.limit") != nested.npos &&
           nested.substr(guards[0].action_begin, guards[0].action_end - guards[0].action_begin) ==
               "throw Failure(\"queue full\");",
           "a multiline guard keeps its immediate action, excluding comments and nested callbacks");
    expect(declaration_guards("bool broken() { if (n > ) {}", "src/broken.cpp").empty() &&
           declaration_guards(nested + std::string(65536, ' '), "src/large.cpp").empty(),
           "broken and over-budget syntax never nominates a guard");

    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    const std::string header = "export function acceptParcel(parcel: Parcel) {\n";
    const auto implementation = [&](const std::string& field) {
        std::string text = header;
        for (int i = 0; i < 44; ++i) text += "  checkpoint(parcel);\n";
        return text + "  if (parcel." + field + " !== expectedWeight) return false;\n  return true;\n}\n";
    };
    const auto local = implementation("weight");
    const auto remote = implementation("grossWeight");
    f.write("one.ts", local);
    f.write("two.ts", remote);
    f.write("use.ts", "import {acceptParcel} from './two';\nacceptParcel(input);\n");
    f.write("other.ts", "import {acceptParcel} from './one';\nacceptParcel(input);\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    std::map<std::string, std::string> paths;
    for (const auto& input : binding.generated_snapshot->manifest().at("source_fact_sources"))
        if (input.at("status") == "scanned") paths.emplace(input.at("path"), input.at("content_hash"));
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open decision tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    SourceTerminology terms;
    terms.build(db.get(), binding, paths);
    const auto graph = load_source_graph(binding);
    const auto call = [&](std::string_view path) -> RelatedLink {
        for (const auto& link : graph.links)
            if (link.path == path && link.kind == "source-call" && link.target == "acceptParcel" &&
                link.status == "resolved") return {&link, false};
        throw std::runtime_error("missing resolved parcel call");
    };
    const std::array links{call("use.ts"), call("other.ts")};
    Json bodies = Json::array();
    for (const auto* path : {"one.ts", "two.ts"})
        bodies.push_back({{"path", path}, {"start_line", 1}, {"end_line", 1}, {"byte_start", 0},
            {"byte_end", header.size()}, {"text", header}, {"range_origin", "implementation-window"},
            {"source_content_hash", paths.at(path)}});
    constexpr std::string_view question = "Where does acceptParcel compare the expected weight?";
    SourcePassageQuery words(db.get(), question, false, false);
    SourcePreference plan{SourceFocus::lexical, {}};
    plan.owner_index = &terms;
    plan.passages = &words;
    const auto only = std::span(links).first(1);
    expect(!DecisionSite::select(plan, question, bodies, {}, 2) &&
           !DecisionSite::select(plan, question, bodies, links, 2) &&
           !DecisionSite::select(plan, question, bodies, only, 1),
           "namesakes need a single resolved target inside the selection");
    const auto site = DecisionSite::select(plan, question, bodies, only, 2);
    expect(site && site->index == 1, "one resolved call selects the matching declaration");
    const auto result = site->excerpt(binding, plan, question, bodies, remote);
    expect(result && result->at("path") == "two.ts" && result->at("start_line") <= 46 &&
           result->at("end_line") >= 46 && result->at("target_symbol") == "acceptParcel" &&
           result->at("byte_end").get<std::size_t>() - result->at("byte_start").get<std::size_t>() <= 640,
           "the extra body comes from the pinned peer declaration and keeps the detail budget");
    auto wrong = *site;
    --wrong.owner_end;
    expect(!wrong.excerpt(binding, plan, question, bodies, remote),
           "the complete graph range must agree with syntax");
    rejected([&] { site->excerpt(binding, plan, question, bodies, local); },
             "source-read-span-mismatch");
    plan.target_file = "one.ts";
    expect(!DecisionSite::select(plan, question, bodies, only, 2), "graph cannot override an explicit file scope");
}

void decision_inventory_checks(const fs::path& parent) {
    Fixture f(parent);
    const std::string path = "src/packing.cpp";
    std::string text = "int first_tag() { return 0; }\n";
    const auto lead = text;
    for (int i = 0; i < 70; ++i)
        text += "int packing_tag_" + std::to_string(i) + "() { return 1; }\n";
    text += "bool accept_batch(const Batch& batch) {\n"
            "    const bool empty = batch.items.size() == 1;\n";
    for (int i = 0; i < 30; ++i) text += "    audit(batch);\n";
    const auto guard = text.size();
    text += "    if (batch.items.size() >= 256) return false;\n    return !empty;\n}\n";
    f.write(path, text);
    f.publish();
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open decision inventory tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const std::map<std::string, std::string> sources{{path, fnv1a64(text)}};
    SourceTerminology terms;
    terms.build(db.get(), f.options, sources);
    expect(terms.overlapping(path, 1, 1000, true).empty() && !terms.overlapping(path, 1, 1000, false).empty(),
           "name starts overflow independently of complete syntax ranges");
    const auto bodies = Json::array({Json{{"path", path}, {"start_line", 1}, {"end_line", 1},
        {"byte_start", 0}, {"byte_end", lead.size()}, {"text", lead}, {"range_origin", "syntax-partition"},
        {"source_content_hash", sources.at(path)}}});
    constexpr std::string_view question = "Where does accept_batch check the maximum number of items?";
    SourcePassageQuery words(db.get(), question, false, false);
    SourcePreference plan{SourceFocus::lexical, {}};
    plan.owner_index = &terms;
    plan.passages = &words;
    const auto site = DecisionSite::select(plan, question, bodies, {}, 1);
    const auto result = site ? site->excerpt(f.options, plan, question, bodies, text) : std::nullopt;
    expect(result && result->at("byte_start") <= guard && result->at("byte_end") > guard &&
           result->at("target_symbol") == "accept_batch",
           "a bounded range lookup finds the guard instead of an earlier assignment with the same operands");
}

void passage_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions.push_back(".md");
    const auto content = billing_source();
    f.write("src/billing.cpp", content);
    f.write("src/before.cpp", "void compare_invoice_rows(int left, int right);\n"
            "void run() { compare_invoice_rows(1,2); } // comparing invoice rows\n");
    f.write("src/comment.cpp", "/* Comparing invoice rows between two ledgers.\n"
            "bool compare_invoice_rows(int a, int b) { return true; }\n*/\n");
    f.write("src/example.md", "Comparing invoice rows across ledgers\n```cpp\n"
            "bool compare_invoice_rows(int a, int b) { return true; }\n```\n");
    for (int i = 0; i < 16; ++i)
        f.write("src/display" + std::to_string(i) + ".cpp",
                "// Comparing invoice rows between two ledgers.\n"
                "void present() { label(\"The stored ticket expired before checkout.\"); }\n");
    f.write("src/guard.cpp", "void guard(Ticket ticket) { if (expired(ticket)) fail(\"Stored ticket expired.\"); }\n");
    f.write("src/store.cpp", "void ParcelBook::read_image() {}\n" + std::string(1050, ' ') +
            "\nvoid ParcelBook::store() { writePage(); }\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    const auto cache = f.base / "cache";
    const std::string question = "Where are invoice rows compared between two ledgers?";
    Json stable;
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex index(binding, cache);
        auto result = index.context_at_snapshot(binding, question);
        const auto& candidates = result.at("results")[0].at("candidates");
        const auto& context = result.at("context");
        const auto& bodies = context.at("bodies");
        const auto& first = bodies.at(0);
        expect(first.at("path") == "src/billing.cpp" && first.at("start_line") == 2 &&
               first.at("text").get<std::string>().starts_with("bool compare_invoice_rows("),
               "an implementation precedes callers, prototypes, comments and documentation examples");
        std::set<std::string> files;
        for (const auto& c : candidates) files.insert(c.at("path").get<std::string>());
        expect(files.size() == 8 && candidates.size() == 8 && bodies.size() <= 12,
               "passage reranking preserves broad file coverage and budgets");
        const auto rest = std::find_if(bodies.begin(), bodies.end(), [](const Json& b) {
            return b.at("range_origin") == "implementation-continuation";
        });
        expect(rest != bodies.end() && rest->at("role") == "related" && rest->at("path") == first.at("path") &&
               rest->at("byte_start") == first.at("byte_end") && rest->at("target_symbol") == "compare_invoice_rows" &&
               rest->at("text").get<std::string>().find("return left == right;") != std::string::npos &&
               rest->at("text").get<std::string>().find("adjacentUnrelatedFunction") == std::string::npos,
               "only the verified continuation of the chosen declaration may join the excerpts");
        for (const auto* part : {&first, &*rest}) {
            const auto begin = part->at("byte_start").get<std::size_t>(), end = part->at("byte_end").get<std::size_t>();
            const auto text = content.substr(begin, end - begin);
            expect(end > begin && end - begin <= 1024 && part->at("text") == text &&
                   part->at("span_hash") == fnv1a64(text) && part->at("source_content_hash") == fnv1a64(content),
                   "exact hash and byte range for the header and its continuation");
        }
        const auto partial = index.selected_context_at_snapshot(binding, question);
        expect(partial.at("context").dump().find("implementation-continuation") == std::string::npos,
               "a selected-only refresh never infers a continuation");
        index.release_cached_pages();
        index.release_cached_pages();
        expect(index.selected_context_at_snapshot(binding, question).at("context") == partial.at("context") &&
               index.context_at_snapshot(binding, question).at("context") == context,
               "reloading private pages changed the selected or complete evidence");
        if (pass == 0) stable = context;
        else expect(stable == context && result.at("cache").at("status") == "restored",
                    "cold and restored readers select the same passages");
        const auto diagnostic = index.context_at_snapshot(binding, "Where is the stored ticket rejected when it has expired?");
        expect(diagnostic.at("context").at("bodies")[0].at("path") == "src/guard.cpp",
               "a matching diagnostic must be corroborated by code");
        const auto save = index.context_at_snapshot(binding, "Where is the parcel book image stored?");
        expect(save.at("context").at("bodies")[0].at("text").get<std::string>().find("writePage()") != std::string::npos,
               "a full qualified operation beats the shared owner prefix of its sibling");
    }
}

// The implementation uses different operations and identifier boundaries
// than the question. All the easy lexical hits are labels or examples.
void depot_sources(Fixture& f, int labels) {
    for (int i = 0; i < labels; ++i)
        f.write("src/label" + std::to_string(i) + ".cpp",
                "void hint() { showMessage(\"Delete duplicate parcels at the depot\"); }\n");
    f.write("src/tests/depot.cpp", "void sample() { shutdown(); depot.deleteDuplicateParcels(); }\n");
    f.write("src/zz_owner.cpp", "void stopDispatcher() { depot.erase(cloneParcel()); }\n");
}

void script_passage_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions.push_back(".ts");
    const std::string prefix = "// Public operations\n";
    f.write("src/express.ts", prefix +
        "export const saveTicketStub = async <T extends string>(id: T): Promise<T> => accept(id);\n");
    f.write("src/ordinary.ts", prefix +
        "export function openLedgerPage({\n  page,\n  index\n}: { page: Page; index: number }) { return page[index]; }\n");
    f.write("src/default.ts", prefix +
        "export function findNextDepot(input: Depot = {}): Depot | undefined { return input; }\n");
    f.write("src/choice.ts", prefix +
        "export const parseCargoRecord = (data: Data): Record | undefined => data.entry;\n");
    f.write("src/inspect.ts", "export function inspectCargoRecord(data: Data) { return data.entry; }\n");
    f.write("src/distractor.ts", "export function CargoRecord({ title }: Props) { return title; }\n");
    f.write("src/labels.ts",
        "/*\nexport const saveTicketStub = (id: number) => display(id);\n*/\n"
        "const label = `\nexport function openLedgerPage({page}) { return page; }\n`;\n"
        "export const findNextDepot = (fallback);\n"
        "function demo() { parseCargoRecord(sample); }\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    Json baseline = Json::array();
    for (int pass = 0; pass != 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        Json current = Json::array();
        for (const auto& [question, file] : std::vector<std::pair<std::string, std::string>>{
                {"Where do we save a ticket stub?", "express"},
                {"How do we open a ledger page?", "ordinary"},
                {"Where do we find the next depot?", "default"},
                {"Which function can parse the cargo record?", "choice"},
                {"Where does the code examine a cargo record?", "inspect"}}) {
            const auto result = reader.context_at_snapshot(binding, question);
            const auto& bodies = result.at("context").at("bodies");
            const auto& first = bodies.at(0);
            if (first.at("path") != "src/" + file + ".ts" || first.at("range_origin") != "implementation-window")
                throw std::runtime_error("Expected the implementation in " + file + " for " + question +
                                         ", received " + first.at("path").dump() + " " + first.at("range_origin").dump());
            if (file != "inspect")
                expect(first.at("start_line") == 2 && first.at("byte_start") == prefix.size(),
                       "the matched window must start at the original declaration");
            for (const auto& body : bodies)
                expect(body.at("path") != "src/labels.ts" || body.at("range_origin") != "implementation-window",
                       "quoted headers, ordinary calls and parenthesized values do not declare operations");
            expect(result.at("context").at("relations").empty(), "a lexical name cannot invent a call");
            current.push_back(bodies);
        }
        if (!pass) baseline = current;
        else expect(baseline == current, "script declarations survive a cache restore");
    }
}

void named_invocation_checks() {
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open invocation tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const auto question = "How does ParcelDesk.book go through stage and issueLabel?";
    SourcePassageQuery words(db.get(), question, true, false);
    const std::string prefix =
        "class ParcelDesk {\n  void book() { enqueue(() -> stage()); }\n  void stage() {\n";
    const std::string middle =
        "    // printer.issueLabel(fake);\n    String label = \"printer.issueLabel(fake)\";\n"
        "    withPrinter(() -> {\n      printer.issueLabel(\n          parcel);\n    });\n";
    const std::string end = "  }\n}\n";
    const auto select = [&](const std::string& text, std::string_view query, bool shown = false,
                            std::size_t limit = 65536, JavaInvocations::Binding binding = {}) {
        Json lead{{"path", "src/ParcelDesk.java"}, {"state", "complete"}, {"text", prefix},
            {"source_content_hash", fnv1a64(text)}, {"start_line", 1}, {"end_line", 3},
            {"byte_start", 0}, {"byte_end", prefix.size()}};
        Json bodies = Json::array({lead});
        if (shown) bodies.push_back({{"path", "src/ParcelDesk.java"}, {"byte_start", prefix.size()},
                                      {"byte_end", text.size()}});
        DecisionBudget budget;
        budget.bytes = limit;
        return named_invocation(words, query, bodies, lead, text, budget, binding);
    };
    const auto source = prefix + middle + end;
    const auto part = select(source, question);
    const std::string call = "      printer.issueLabel(\n          parcel);\n";
    expect(part && part->at("target_symbol") == "stage" && part->at("start_line") == 7 &&
           part->at("end_line") == 8 && part->at("span_hash") == fnv1a64(call) &&
           part->at("source_content_hash") == fnv1a64(source) && !part->contains("relation_kind") &&
           source.substr(part->at("byte_start").get<std::size_t>(), call.size()) == call,
           "show the complete deferred invocation without asserting execution");
    expect(!select(source, question, true) && !select(source, question, false, source.size() - 1) &&
           !select(source, "Where does ParcelDesk.book call issueLabel?") &&
           !select(source, "Where does MailRoom.stage call issueLabel?") &&
           !select(source, "How does ParcelDesk.stage use issueLabel and sendNotice?"),
           "duplicate span, exhausted budget or missing owner must not nominate a call");
    for (const auto& other : {
             prefix + middle + "    other.issueLabel(parcel);\n" + end,
             prefix + middle + "  }\n  void stage(int flags) {\n" + end,
             prefix + middle + "    invalid = ;\n" + end,
             prefix + "    // printer.issueLabel(fake);\n    String s = \"issueLabel()\";\n" + end,
             prefix + "    class Inner { void other() { printer.issueLabel(parcel); } }\n" + end,
             prefix + "  }\n  void other() { printer.issueLabel(parcel);\n" + end})
        expect(!select(other, question), "ambiguous, malformed or unrelated call crossed a Java declaration");

    const std::string file = "src/ParcelDesk.java";
    const auto mixed = prefix + middle + "    carrier.sendNotice();\n    log.noteEvent();\n    log.noteEvent();\n" + end;
    JavaInvocations cache;
    const JavaInvocations::Binding binding{&cache, &file};
    const auto first = select(mixed, question, false, 65536, binding);
    const auto follow = "Where does ParcelDesk.stage sendNotice?";
    const auto next = select(std::string(mixed), follow, false, 65536, binding);
    expect(first && next && next == select(mixed, follow) && next->at("start_line") == 10 && cache.hits() == 1,
           "reuse a complete Java walk with a different callee and fresh source storage");
    expect(!select(mixed, "Where does ParcelDesk.stage noteEvent?", false, 65536, binding) &&
           cache.hits() == 2, "a later duplicate must remain ambiguous on a hit");
    expect(!select(mixed, question, false, mixed.size() - 1, binding) && cache.hits() == 2 &&
           !select(mixed, question, true, 65536, binding) && cache.hits() == 3,
           "cached Java calls cannot bypass byte or overlapping-range checks");
    expect(!JavaInvocations::find(binding, mixed, "ParcelDesk", 1, 2, "issueLabel") &&
           !JavaInvocations::find(binding, mixed, "Other", 1, 3, "issueLabel") && cache.hits() == 3,
           "a changed visible header or class must not inherit the prior lexical owner");
    const std::string other = "src/sibling/ParcelDesk.java";
    expect(!select(prefix + middle + "    next.issueLabel(order);\n" + end, question, false, 65536,
                   {&cache, &other}) && cache.hits() == 3, "files with equal stems are independent");
    std::string dense = prefix + middle;
    for (int n = 0; n < 60; ++n) dense += "    work();\n";
    JavaInvocations overflow;
    expect(select(dense + end, question, false, 65536, {&overflow, &file}) &&
           select(dense + end, question, false, 65536, {&overflow, &file}) && !overflow.hits() &&
           !select(dense + "    next.issueLabel(order);\n" + end, question, false, 65536, {&overflow, &other}),
           "overflow must complete the original walk and reject duplicates beyond the cache");
}

void python_operation_checks(const fs::path& parent) {
    const std::string module = "Where does dispatch_orders validate addresses and issue labels?";
    std::vector<std::string> seeds{"docs/guide.md", "src/dispatch_orders.py"};
    expect(python_operation_file(seeds, module, {}) == &seeds[1] &&
           !python_operation_file(seeds, "Where is label printing handled?", {}),
           "only an explicit script may supplement a non-Python lead");
    seeds.push_back("other/dispatch_orders.py");
    expect(!python_operation_file(seeds, module, {}) &&
           python_operation_file(seeds, module, seeds[1]) == &seeds[1],
           "a filename collision needs explicit scope");
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open Python operation tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const auto select = [&](const std::string& text, std::string_view question, int first, int last,
                            std::size_t slots = 4, DecisionBudget budget = {}) {
        const auto offsets = source_line_offsets(text);
        const auto begin = offsets.at(first - 1), end = static_cast<std::size_t>(last) < offsets.size()
            ? offsets.at(last) : text.size();
        Json lead{{"path", "src/dispatch_orders.py"}, {"state", "complete"}, {"text", text.substr(begin, end - begin)},
            {"source_content_hash", fnv1a64(text)}, {"start_line", first}, {"end_line", last},
            {"byte_start", begin}, {"byte_end", end}};
        SourcePassageQuery words(db.get(), question, true, false);
        auto parts = python_operation_details(words, question, Json::array({lead}), lead, text, budget, slots);
        expect(parts.size() <= slots, "Python evidence exceeded related body slots");
        for (const auto& part : parts) {
            const auto start = part.at("byte_start").get<std::size_t>(), stop = part.at("byte_end").get<std::size_t>();
            expect(start < stop && stop <= text.size() && stop - start <= 1024 && (stop <= begin || start >= end) &&
                   part.at("span_hash") == fnv1a64(text.substr(start, stop - start)) &&
                   part.at("source_content_hash") == fnv1a64(text) && !part.contains("relation_kind"),
                   "Python stages need disjoint observed bytes without inferred relations");
        }
        return parts;
    };
    const std::string source =
        "def parcel_cost(order):\n    base_cost = order.amount\n    compute_tax(order)\n"
        "    return apply_freight_discount(base_cost)\n\n"
        "cost = parcel_cost(order)\nwrite_invoice_pdf(cost)\nsecond = parcel_cost(revised)\n";
    const auto question = "How does parcel_cost compute tax and apply freight discount before writing the invoice PDF?";
    const auto parts = select(source, question, 6, 6);
    const auto includes = [](const auto& rows, int line) {
        return std::any_of(rows.begin(), rows.end(), [&](const auto& row) {
            return row.at("start_line") <= line && row.at("end_line") >= line;
        });
    };
    expect(includes(parts, 1) && includes(parts, 3) && includes(parts, 4) && includes(parts, 7),
           "a visible module call can lead to a function, its work and the later output");
    for (const auto& part : parts)
        expect(part.at("start_line") == 7 ? !part.contains("target_symbol") :
               part.at("target_symbol") == "parcel_cost", "module output is not a function statement");
    expect(!includes(select(source + "write_invoice_pdf(second)\n", question, 6, 6), 7),
           "do not pick between two matching outputs");
    expect(select(source, question, 6, 6, 1).size() == 1 &&
           select(source, question, 6, 6, 4, DecisionBudget{1, 65536, 1}).empty() &&
           select(source, question, 6, 6, 4, DecisionBudget{64, 1, 1}).empty() &&
           select(source, question, 6, 6, 4, DecisionBudget{64, 65536, 0}).empty(),
           "Python operation probes must respect every budget");
    for (const auto& other : {source + "bad =\n", source + "def parcel_cost(order): return 0\n",
            source + "def unrelated():\n    def nested(): pass\n",
            std::string("def parcel_cost(order):\n    return apply_freight_discount(order)\n\n\n\n"
                        "note = 'parcel_cost(order)'  # parcel_cost(order)\n")})
        expect(select(other, question, 6, 6).empty(), "no guessed scope after ambiguity, a comment or syntax recovery");
    const auto script = "p = load_orders()\n# upload_batch(p)\ncaption = 'upload_batch(p)'\n"
                        "if pending:\n    upload_batch(p)\nelse:\n    archive_invoice(p)\n";
    const auto block = select(script, "Where does dispatch_orders load orders and upload a batch or archive an invoice?", 1, 1);
    expect(block.size() == 1 && block.front().at("start_line") == 4 && block.front().at("end_line") == 7 &&
           !block.front().contains("target_symbol"), "keep both branches and skip comments and strings");
    expect(select(script, "Where does another_script upload a batch and archive an invoice?", 1, 1).empty(),
           "only a named module or a verified function can expand");

    Fixture f(parent);
    f.options.profile.source_fact_extensions.push_back(".py");
    const auto& path = seeds[1];
    f.write(path, source);
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    const std::map<std::string, std::string> inventory{{path, fnv1a64(source)}};
    const auto offsets = source_line_offsets(source);
    const auto call = source_physical_view(source, offsets, 6, 6);
    const Json ranked = Json::array({{{"path", path}, {"byte_start", offsets[5]}, {"byte_end", offsets[6]},
        {"start_line", 6}, {"end_line", 6}, {"source_content_hash", fnv1a64(source)},
        {"range_origin", "syntax-partition"}, {"span_hash", fnv1a64(call)}}});
    SourceContextCache cache;
    const auto collect = [&](const std::string& prompt, SourceContextCache* reuse,
                             SourceContextScope scope = SourceContextScope::with_relations) {
        SourcePassageQuery words(db.get(), prompt, true, false);
        SourcePreference preference;
        preference.passages = &words;
        return collect_source_context(binding, binding.generated_snapshot->id(), ranked, inventory,
            std::nullopt, prompt, scope, nullptr, QuestionIntent::implementation, &preference, nullptr, reuse);
    };
    const auto other_question = "How does parcel_cost compute tax and apply freight discount?";
    const auto expected = collect(question, nullptr);
    const auto other = collect(other_question, nullptr);
    expect(expected != other && includes(expected.at("bodies"), 7) && !includes(other.at("bodies"), 7),
           "two questions must require different evidence in this fixture");
    expect(collect(other_question, &cache) == other && !cache.python.hits() &&
           collect(question, &cache) == expected && collect(other_question, &cache) == other && cache.python.hits() == 2,
           "the filling question cannot filter later queries or leak its matches");
    expect(collect(question, &cache, SourceContextScope::selected).at("bodies").size() == 1 && cache.python.hits() == 2,
           "a selected-only refresh cannot expand a cached script");
    const auto mtime = fs::last_write_time(f.options.root / path);
    auto changed = source;
    changed.replace(changed.find("freight"), 7, "storage");
    f.write(path, changed);
    fs::last_write_time(f.options.root / path, mtime);
    rejected([&] { collect(question, &cache); }, "source-read-hash-mismatch");
    expect(cache.python.hits() == 2, "verification must precede syntax reuse");
}

void python_cache_checks() {
    const std::array<std::string, 6> files{"a.py", "b.py", "c.py", "d.py", "e.py", "f.py"};
    const auto run = [&](PythonStepCache::Binding file, const std::string& text, std::size_t records,
                         std::string_view needle) {
        auto result = PythonStepCache::match(file, text, records, [&](auto ids) -> std::uint64_t {
            return ids.find(needle) == ids.npos ? 0 : 1;
        });
        Json out = Json::array({records});
        for (const auto& scope : result) {
            out.push_back({scope.name, scope.first, scope.header_end, scope.last});
            for (const auto& step : scope.steps)
                out.push_back({step.first, step.last, step.terms, step.direct_calls});
        }
        return out;
    };
    const std::string code =
        "@checked\ndef pack(\n    batch):\n    'pack shadow'\n    return wrap(batch)\n"
        "order = pack(load())\n# unrelated\ndef ship(box):\n    return send(box)\nship(order)\n";
    PythonStepCache cache;
    const PythonStepCache::Binding file{&cache, &files[0]};
    const auto all = run({}, code, 64, "");
    expect(run(file, code, 1, "") == run({}, code, 1, "") && run(file, code, 64, "shadow") ==
           run({}, code, 64, "shadow") && !cache.hits(), "a truncated walk must not seed the cache");
    for (const auto* needle : {"pack", "load", "send", "wrap", "shadow", ""})
        for (std::size_t n = 1; n <= 7; ++n)
            expect(run(file, std::string(code), n, needle) == run({}, code, n, needle),
                   "warm syntax must reproduce scopes, calls and remaining records using fresh bytes");
    expect(cache.hits() == 42, "the complete tree should serve every bounded question");
    for (std::size_t i = 1; i <= 4; ++i)
        expect(run({&cache, &files[i]}, code, 64, "") == all, "independent file cache miss");
    expect(cache.hits() == 42 && run(file, code, 64, "") == all && cache.hits() == 42,
           "a fifth script evicts the first layout without losing evidence");
    PythonStepCache replacement;
    expect(run({&replacement, &files[0]}, code, 64, "") == all && !replacement.hits(),
           "an independent reader cannot reuse another generation");

    std::string dense, wide = "probe(";
    for (int i = 0; i < 170; ++i) dense += "skip()\n";
    for (int i = 0; i < 1030; ++i) wide += "arg,";
    wide += ")\n";
    const std::string tail = "target()\n";
    for (const auto& input : {dense + tail, wide + tail, "#" + std::string(65536 - tail.size() - 2, 'x') + "\n" + tail,
                              code + "bad =\n", code + "class Nested: pass\n"}) {
        PythonStepCache bounded;
        const auto expected = run({}, input, 64, "target");
        if (input.ends_with(tail)) expect(expected.size() == 3, "large layout lost its final statement");
        for (int i = 0; i < 2; ++i)
            expect(run({&bounded, &files[5]}, input, 64, "target") == expected && !bounded.hits(),
                   "oversized or incomplete layouts cannot be reused");
    }
}

void large_member_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    const std::string path = "src/TripPlanner.java";
    std::string source = "class TripPlanner {\n    void preview() { buildJourney(); }\n";
    for (int i = 0; i < 70; ++i) source += "    void extra" + std::to_string(i) + "() {}\n";
    source += "    @Deprecated\n    void buildJourney() {\n        start();\n";
    for (int i = 0; i < 180; ++i) source += "        go();\n";
    source += "        finish();\n    }\n}\n";
    f.write(path, source);
    const auto wide = std::string(5000, 'x');
    f.write("src/Route.ts", "export class Route {\n  preview() { this.depart(); }\n"
            "  depart() {\n    board();\n    // " + wide + "\n  }\n}\n");
    f.write("src/Station.java", "class Station {\n  void start() {\n    // " + wide +
            "\n  }\n  void start(int code) {}\n}\n");
    f.write("src/Depot.java", "class Depot {\n  class Inner {\n    void park() {\n      // " +
            wide + "\n    }\n  }\n}\n");
    f.write("src/a/Platform.java", "package a;\nclass Platform {\n  void open() {\n    // " + wide + "\n  }\n}\n");
    f.write("src/b/Platform.java", "package b;\nclass Platform {\n  void open() {}\n}\n");
    f.write("src/a/Coach.java", "package a;\nclass Coach {\n  void depart() {\n"
            "    assign(new Crew() {\n      public void depart() { check(); }\n    });\n    // " +
            wide + "\n  }\n}\n");
    f.write("src/b/Coach.java", "package b;\nclass Coach {\n  void park() {}\n}\n");
    f.write("src/Terminal.java", "class Terminal {\n    void waitForTrain(" + wide + " arg) {\n    }\n}\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        for (const auto* q : {"Where is TripPlanner.buildJourney defined?", "TripPlanner.buildJourney",
                              "TripPlanner.buildJourney()",
                              "Show the definition of TripPlanner#buildJourney"}) {
            const auto response = reader.context_at_snapshot(binding, q);
            const auto& lead = response.at("context").at("bodies").front();
            const auto text = lead.at("text").get<std::string>();
            expect(lead.at("path") == path && lead.value("target_symbol", "") == "buildJourney" &&
                   text.starts_with("    @Deprecated\n    void buildJourney() {\n        start();") &&
                   text.ends_with('\n') && text.size() <= 1024 && lead.at("span_hash") == fnv1a64(text) &&
                   text == source.substr(lead.at("byte_start").get<std::size_t>(), text.size()),
                   "a large method must expose its verified opening despite distant calls and unrelated declarations");
        }
        const auto ts = reader.context_at_snapshot(binding, "Where is Route.depart defined?");
        const auto& lead = ts.at("context").at("bodies").front();
        expect(lead.value("target_symbol", "") == "depart" && lead.at("text") == "  depart() {\n    board();\n",
               "a byte-limited method must end before an oversized line");
        const auto nested = reader.context_at_snapshot(binding, "Where is Coach.depart defined?");
        const auto& outer = nested.at("results")[0].at("candidates").front();
        expect(outer.at("path") == "src/a/Coach.java" && outer.at("start_line") == 3 &&
               outer.at("range_origin") == "named-declaration-window",
               "a callback declared strictly inside the requested method cannot be its overload");
        const auto incoming = reader.context_at_snapshot(binding, "Who calls TripPlanner.buildJourney?");
        const auto& caller = incoming.at("results")[0].at("candidates").front();
        expect(caller.at("range_origin") == "call-declaration-window" && caller.at("call_sites") == 1,
               "a caller question must preserve the existing graph evidence");
        for (const auto* q : {"Where is Station.start defined?", "Where is Depot.park defined?",
                              "Where is Terminal.waitForTrain defined?", "Where is Platform.open defined?",
                              "Where is TripPlanner.buildJourney not defined?"}) {
            const auto result = reader.context_at_snapshot(binding, q);
            for (const auto& row : result.at("results")[0].at("candidates"))
                expect(row.at("range_origin") != "named-declaration-window",
                       "an ambiguous, oversized or excluded declaration must not receive an opening");
        }
    }
    const auto digest = [](const std::string& text) { return fnv1a64(text); };
    IncrementalSources prior(digest);
    (void)generate_outputs(f.options.profile, f.options.root, nullptr, &prior);
    f.write("src/A.java", "class A {}\n");
    IncrementalSources next(digest);
    next.previous = std::move(prior.next);
    const auto updated = generate_outputs(f.options.profile, f.options.root, nullptr, &next);
    const auto& glossary = updated.files.at(std::string(kSourceGlossaryFile));
    expect(next.reused() && glossary.find("\tbuildJourney\n") != std::string::npos &&
           glossary.find("\topen\n") == std::string::npos &&
           updated.files == generate_outputs(f.options.profile, f.options.root).files,
           "incremental method openings must rebind file ordinals and preserve ambiguity");
    f.publish();
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    SourceDiscoveryIndex reader(binding);
    const auto stamp = fs::last_write_time(f.options.root / path);
    source.replace(source.find("finish"), 6, "return");
    f.write(path, source);
    fs::last_write_time(f.options.root / path, stamp);
    rejected([&] { reader.context_at_snapshot(binding, "Where is TripPlanner.buildJourney defined?"); },
             "source-read-hash-mismatch");
}

void member_window_checks(const fs::path& parent) {
    large_member_checks(parent);
    Fixture f(parent);
    f.options.profile.source_fact_extensions.insert(f.options.profile.source_fact_extensions.end(), {".java", ".ts"});
    const auto pad = "// " + std::string(1010, 'z') + "\n";
    const std::string source = "export class WeatherStation {\n"
        "  constructor() { this.measure(); }\n"
        "  preview() { return this.measure(); }\n" + pad +
        "  measure() {\n    return sensor.read(altitude);\n  }\n}\n";
    f.write("src/instruments.ts", source);
    f.write("src/Relay.java", "class Relay {\n  Relay() { initialize(); }\n" + pad +
            "  void submit() { write(); }\n" + pad + "  void write() { persist(); }\n}\n");
    f.options.profile.source_fact_extensions.push_back(".css");
    f.write("src/theme.css", "/* theme.css button hover rules */\n.label { color: red; }\n/*" +
        std::string(980, 'x') + "*/\n.card:hover { border: solid; }\n.card:hover .icon { opacity: 1; }\n");
    const auto secret = "sk-" + std::string(64, 'Q');
    f.write("src/SignalPanel.java", "class SignalPanel {\n"
            "  SignalPanel() { flash(); }\n"
            "  void flash() { other.blink(); }\n"
            "  void write(int n) { store(n); }\n"
            "  void write(String s) { print(s); }\n"
            "  void unlock() {\n    // token = \"" + secret + "\";\n    open();\n  }\n"
            "  static class Remote {\n    void blink() { lamp.turnOn(); }\n  }\n}\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    Json first;
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        const auto pair = reader.context_at_snapshot(binding,
            "In Relay.java, where do submit and write run? Show both method bodies.");
        const auto& picked = pair.at("results")[0].at("candidates");
        expect(picked.size() >= 2 && picked[0].at("path") == "src/Relay.java" &&
               picked[1].at("path") == "src/Relay.java" &&
               std::set{picked[0].value("target_symbol", ""), picked[1].value("target_symbol", "")} ==
                   std::set<std::string>{"submit", "write"}, "a file extension is not a qualified member name");
        const auto css = reader.context_at_snapshot(binding, "Which CSS rules in theme.css show button hover?");
        const auto& style = css.at("context").at("bodies").front();
        expect(style.at("path") == "src/theme.css" && style.at("start_line") <= 4 && style.at("end_line") >= 5 &&
               style.at("text").get<std::string>().find(".card:hover .icon") != std::string::npos,
               "a comment must not outrank matching CSS selectors");
        for (const auto* query : {"WeatherStation.measure", "Where does WeatherStation.measure read altitude?"}) {
            const auto result = reader.context_at_snapshot(binding, query);
            const auto& body = result.at("context").at("bodies").front();
            const auto& candidate = result.at("results")[0].at("candidates").front();
            const auto begin = body.at("byte_start").get<std::size_t>();
            const auto end = body.at("byte_end").get<std::size_t>();
            const auto text = source.substr(begin, end - begin);
            expect(body.value("target_symbol", "") == "measure" && candidate.at("span_hash") == fnv1a64(text) &&
                   text.find("sensor.read(altitude)") != text.npos && text.find("preview") == text.npos &&
                   body.at("text") == text, "a qualified method selects a definition rather than a call");
            if (first.is_null()) first = body;
            else expect(first == body, "a short lookup and an implementation question agree across cache restores");
        }
        for (const auto* query : {"SignalPanel.blink", "SignalPanel.unlock", "SignalPanel.write",
                                  "Who calls SignalPanel.flash?", "Where is SignalPanel.flash not called?"}) {
            const auto result = reader.context_at_snapshot(binding, query);
            if (std::string_view(query) == "SignalPanel.unlock") {
                expect(result.dump().find(secret) != std::string::npos, "member lookup skipped a literal line");
                continue;
            }
            for (const auto& candidate : result.at("results")[0].at("candidates"))
                expect(!candidate.contains("target_symbol"),
                       "nested, hidden, ambiguous and caller requests retain ordinary lexical results");
        }
    }
}

void terminology_checks(const fs::path& parent) {
    Fixture f(parent);
    depot_sources(f, 105);
    f.write("src/empty.cpp", "void stop() { erase(clone()); }\n");
    f.write("src/broker.cpp", "void move() { broker.terminate(); }\n");
    f.write("src/single.cpp", "void deleteOne() { erase(); remove(); }\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    Json initial = Json::array();
    for (int pass = 0; pass != 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        Json current = Json::array();
        const auto lookup = [&](const std::string& query) {
            return reader.query_at_snapshot(binding, {query}).at("results").at(0).at("candidates");
        };
        const auto owners = [](const Json& rows) {
            return std::count_if(rows.begin(), rows.end(), [](const Json& row) {
                return row.at("path") == "src/zz_owner.cpp";
            });
        };
        const auto exact = lookup("delete duplicate parcels depot shutdown");
        expect(exact.size() == 8 && !owners(exact), "ordinary keywords keep the lexical order");
        for (const auto* question : {"Where does the depot delete duplicate parcels during shutdown?",
                                     "How are duplicate parcels deleted when the depot stops?",
                                     "Locate the code that deletes duplicate parcels on depot shutdown."}) {
            const auto rows = lookup(question);
            expect(rows.size() == 8 && owners(rows) == 1, "independent concepts can recover a buried implementation");
            std::set<std::string> paths;
            for (const auto& row : rows) paths.insert(row.at("path").get<std::string>());
            expect(paths.size() == 8, "terminology evidence does not displace file diversity");
            expect(!paths.contains("src/single.cpp"), "three spellings of one operation do not corroborate each other");
            current.push_back(rows);
        }
        if (!pass) initial = current;
        else expect(current == initial, "restored vocabulary reranking is stable");
        expect(!owners(lookup("Where does the depot never delete duplicate parcels during shutdown?")) &&
               !owners(lookup("Where does the depot delete \"duplicate parcels\" during shutdown?")) &&
               !owners(lookup("Where does the depot test delete duplicate parcels during shutdown?")),
               "literal, negative and explicit test questions retain their lexical route");
        expect(!owners(lookup("Where are duplicate parcels deleted during depot shutdown in src/sample.cpp?")),
               "an explicit path bypasses vocabulary expansion");
        const auto anchors = lookup("Where does the courier discard copies on termination?");
        expect(anchors.size() == 1 && anchors[0].at("path") == "src/broker.cpp",
               "the direct stem survives but aliases alone cannot admit other files");
    }
}

void local_terminology_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions.push_back(".ts");
    const auto padding = std::string(1050, ' ') + "\n";
    // The remote use has one ordinary anchor. Only the local alias can
    // connect it to the second topic, even though the names differ entirely.
    const std::string use = "void ship() { Hub::book(parcel); }\n";
    f.write("src/owner.cpp", "using Hub = Harbor;\n" + padding + use);
    f.write("src/unrelated.cpp", use);
    f.write("src/note.cpp", "/* using Hub = Harbor; */\n" + padding + use);
    f.write("src/conflict.cpp", "using Hub = Harbor;\nusing Hub = Another;\n" + padding + use);
    f.write("src/client.ts", "import { Harbor as Dock } from './logistics';\n" + padding +
            "export function send() { Dock.book(parcel); }\n");
    for (int i = 0; i < 16; ++i)
        f.write("src/label" + std::to_string(i) + ".cpp",
                "void hint() { display(\"Harbor parcel documents\"); }\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    for (int pass = 0; pass != 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        const auto result = reader.context_at_snapshot(binding, "Where does the harbor process parcel documents?");
        const auto& context = result.at("context");
        std::set<std::string> found;
        for (const auto& body : context.at("bodies")) {
            if (body.at("text").get<std::string>().find("book(parcel)") != std::string::npos)
                found.insert(body.at("path").get<std::string>());
        }
        expect(found == std::set<std::string>{"src/owner.cpp", "src/client.ts"},
               "only an unambiguous alias in the same file can support an independent code anchor");
        expect(context.at("relations").empty(), "a terminology clue cannot establish a relationship");
    }
}

void implementation_detail_checks(const fs::path& parent) {
    Fixture f(parent);
    const auto pad = std::string(1050, ' ') + "\n";
    const std::string action = "    if (expired(ticket)) release(seat);\n";
    const auto source = "void prepare_boarding_queue() { init(); }\n" + pad +
        "void review() {\n" + std::string(820, ' ') + "\n" + action + "    notifyPassenger();\n}\n" + pad +
        "void boarding_queue() { begin(); }\n";
    f.write("src/gate.cpp", source);
    for (int i = 0; i < 12; ++i)
        f.write("src/copy" + std::to_string(i) + ".cpp",
                "void message() { show(\"Seat release for expired tickets in the boarding queue\"); }\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    const auto query = "How does the boarding queue release a seat when a ticket expires?";
    Json previous;
    for (int pass = 0; pass != 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        const auto result = reader.selected_context_at_snapshot(binding, query);
        const auto& bodies = result.at("context").at("bodies");
        const auto detail = std::find_if(bodies.begin(), bodies.end(), [](const Json& body) {
            return body.at("range_origin") == "implementation-detail";
        });
        expect(bodies.at(0).at("range_origin") == "implementation-window" && detail != bodies.end() &&
               detail->at("path") == "src/gate.cpp" && detail->at("text").get<std::string>().find(action) != std::string::npos,
               "a declaration and the distinct operation in the same file can both be inspected");
        const auto begin = detail->at("byte_start").get<std::size_t>(), end = detail->at("byte_end").get<std::size_t>();
        expect(begin < end && end - begin <= 1024 && detail->at("text") == source.substr(begin, end - begin) &&
               detail->at("span_hash") == fnv1a64(source.substr(begin, end - begin)) &&
               (end <= bodies[0].at("byte_start") || begin >= bodies[0].at("byte_end")),
               "a detail preserves hash, original bytes, span budget and non-overlap");
        expect(bodies.size() <= 8 && std::count_if(bodies.begin(), bodies.end(), [](const Json& body) {
            return body.at("path") == "src/gate.cpp";
        }) == 2, "implementation details share the two-per-file budget");
        if (!pass) previous = bodies;
        else expect(bodies == previous, "same-file selection survives a cache restore");
    }
}

constexpr auto sharing_question = "How do multiple threads share a lazy resource?";
constexpr auto sharing_code = "void acquire() { std::call_once(flag, [] { init(data); }); }\n";

void scoped_operation_sources(Fixture& f) {
    const std::string signature = "void consume(std::istream& source)";
    const auto prefix = "/*" + std::string(1014 - signature.size() - 5, 'x') + "*/\n";
    std::string input = prefix + signature + " {\n    char buffer[64];\n"
        "    while (source.read(buffer, 64)) dispatch(buffer, source.gcount());\n";
    for (int i = 0; i < 80; ++i) input += "    flush_pending();\n";
    input += "}\nvoid unrelated() { complete(); }\n";
    const auto chunks = chunk_source_syntax(input, "src/loader.cpp");
    expect(chunks.chunks.size() > 1 && chunks.chunks[0].end == prefix.size() + signature.size(),
           "fixture must split the declaration from the operation");
    f.write("src/loader.cpp", input);
    for (int i = 0; i < 19; ++i)
        f.write("src/card" + std::to_string(i) + ".cpp",
            "const char* caption = \"where socket consumed chunks process stream piece pipe incrementally\";\n");
}

void check_scoped_operations(SourceDiscoveryIndex& reader, const RuntimeOptions& binding, bool routed) {
    for (const auto question : {"Where is a socket consumed in chunks?",
                                "How do we process a stream piece by piece?",
                                "How can a pipe be read incrementally?"}) {
        const auto result = reader.context_at_snapshot(binding, question);
        const auto& ctx = result.at("context");
        if (routed) expect(ctx.at("file_coverage").at("verified_files").get<int>() <= 16,
                           "a scoped operation cannot expand the verified file budget");
        const auto& rows = ctx.at("bodies");
        const auto hit = std::find_if(rows.begin(), rows.end(), [](const auto& row) {
            return row.at("path") == "src/loader.cpp" && row.at("range_origin") == "implementation-detail";
        });
        expect(hit != rows.end(), "recover the declaration across a split signature");
        const auto& bytes = hit->at("text").get_ref<const std::string&>();
        expect(bytes.starts_with("void consume(") && bytes.find("source.gcount()") != bytes.npos &&
               bytes.find("unrelated") == bytes.npos && bytes.ends_with('\n') && bytes.size() <= 1024 &&
               hit->at("span_hash") == fnv1a64(bytes), "return only the verified operation window");
    }
}

void scoped_operation_checks(const fs::path& parent) {
    Fixture f(parent);
    scoped_operation_sources(f);
    f.write("src/units.cpp", "int advance(const char* p, int bytes) {\n"
        "    int ch = 0;\n    int width = utf8proc_iterate(p, bytes, &ch);\n    return width < 0 ? -1 : width;\n}\n");
    f.write("src/walk.cpp", "bool inspect(Node node) {\n"
        "    for (int i = 0; i < node.childCount(); ++i) if (node.child(i).kind() == Token) return true;\n"
        "    return false;\n}\n");
    f.write("src/shelf.cpp", "void filter(const fs::path& root, const fs::path& path) {\n"
        "    if (!permitted(is_relative(root, path))) throw Failure();\n    store(path);\n}\n");
    f.write("src/launcher.cpp", "void perform(const Options& options) {\n"
        "    auto argv = options.args;\n    argv.push_back(options.command);\n    if (!argv.empty()) dispatch(argv);\n}\n");
    f.write("src/locations.cpp", "bool lookup(const fs::path& input) {\n"
        "    auto suffix = input.extension();\n    if (suffix.empty()) return false;\n    return true;\n}\n");
    f.write("src/adjacent.cpp", "void supply(std::istream& input) { if (input.bad()) return; }\n"
        "void dispatch(Packet p) { while (p.read(buffer, 64)) emit(buffer); }\n");
    f.write("src/literal.cpp", "void describe() { if (notes.empty()) return;\n"
        "    print(\"std::istream input; input.read(buffer, 64); input.gcount()\"); }\n");
    f.publish();
    for (int pass = 0; pass < 2; ++pass) {
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(binding);
        SourceDiscoveryIndex reader(binding, f.base / "operation-cache");
        check_scoped_operations(reader, binding, false);
        const auto check = [&](const char* question, const char* path, const char* proof) {
            const auto response = reader.context_at_snapshot(binding, question);
            const auto& rows = response.at("context").at("bodies");
            expect(std::any_of(rows.begin(), rows.end(), [&](const auto& row) {
                return row.at("path") == path && row.at("text").template get<std::string>().find(proof) != std::string::npos;
            }), question);
        };
        check("Where is a malformed Unicode sequence handled?", "src/units.cpp", "utf8proc_iterate");
        check("Which parser examines a token in a child node?", "src/walk.cpp", "node.child(i)");
        check("Where do we guard against paths outside the folder?", "src/shelf.cpp", "!permitted(is_relative");
        check("How is a command constructed to execute a subprocess?", "src/launcher.cpp", "argv.push_back");
        check("How is a command assembled for a terminal?", "src/launcher.cpp", "argv.push_back");
        check("How are suffixes examined while resolving a package?", "src/locations.cpp", "input.extension");
    }
    const auto no_detail = [&](std::string question) {
        f.publish();
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(binding);
        SourceDiscoveryIndex reader(binding, f.base / "operation-cache");
        const auto result = reader.context_at_snapshot(binding, question);
        for (const auto& row : result.at("context").at("bodies"))
            expect(row.at("range_origin") != "implementation-detail", "ambiguous or unrelated clues cannot prove an operation");
    };
    f.write("src/loader.cpp", "void unused() {}\n");
    f.write("src/defaults.cpp", "int check(std::istream& input, int count = input.gcount()) { return count < 0; }\n");
    f.write("src/comment.cpp", "void check(std::istream& input) { /* input.read(buffer, 64); */ if (input.bad()) return; }\n");
    f.write("src/inline.cpp", "void supply(std::istream& s) { if (s.bad()) return; } "
                              "void consume(Packet p) { while (p.read(buffer, 64)) emit(buffer); }\n");
    no_detail("Where is a socket consumed in chunks?");
    f.write("src/two.cpp", "void alpha(std::istream& input) { while (input.read(buffer, 64)) emit(input.gcount()); }\n"
                           "void bravo(std::istream& input) { while (input.read(buffer, 64)) emit(input.gcount()); }\n");
    no_detail("Where is a socket consumed in chunks?");
    f.write("src/shelf.cpp", "void unused() {}\n");
    f.write("src/weak.cpp", "void record(const fs::path& root, const fs::path& path) {\n"
        "    log(is_relative(root, path));\n    if (busy()) return;\n}\n");
    no_detail("Where do we guard against paths outside the folder?");
}

void compound_operation_checks(const fs::path& parent) {
    Fixture f(parent);
    struct Case { const char* question; const char* path; const char* proof; };
    constexpr Case questions[] = {
        {"Where do we compare shipments after concurrent processing?", "src/cargo.cpp", "serial.mass == parallel.mass"},
        {"Could several workers produce different shipment totals?", "src/cargo.cpp", "serial.mass == parallel.mass"},
        {"How are missing or different properties detected?", "src/tally.cpp", "actual.at(key)"},
        {"How are receipts located across prose and source?", "src/ledger.cpp", "code.find(ticket)"},
        {"Where is a repeated argument rejected during ticket registration?", "src/tickets.cpp", "throw Duplicate"},
        {"How does a ticket kind determine its rank?", "src/sorting.cpp", "static_cast<int>"},
        {"What turns a stored line into something a librarian can use?", "src/hydrate.cpp", "book.id = read"},
        {"How does the program prevent a rooted import path starting with a slash?", "src/import.cpp", "value.front()"},
        {"Where are filesystem exceptions translated into messages?", "src/folder.cpp", "issue.code()"}
    };
    std::string captions;
    for (auto& q : questions) captions += "    print(\"" + std::string(q.question) + "\");\n";
    for (int i = 0; i < 16; ++i)
        f.write("src/caption" + std::to_string(i) + ".cpp", "void printAll() {\n" + captions + "}\n");
    f.write("src/cargo.cpp", "bool same_load(Load serial, Load parallel) {\n"
        "    return serial.mass == parallel.mass && serial.id == parallel.id;\n}\n");
    f.write("src/tally.cpp", "bool different(Map expected, Map actual, Key key) {\n"
        "    return !actual.contains(key) || actual.at(key) != expected.at(key);\n}\n");
    f.write("src/ledger.cpp", "int resolve_receipt(Map documents, Map code, Key ticket) {\n"
        "    if (auto a = documents.find(ticket)) return a->id;\n"
        "    if (auto b = code.find(ticket)) return b->id;\n    return 0;\n}\n");
    // The locator words are all in the first partition. Only its verified
    // continuation contains the failure branch.
    const std::string setup = "void accept_arguments(Args args) {\n    bool seen = pending();\n    if (args.empty()) return;\n";
    const auto body = "/*" + std::string(1014 - setup.size() - 5, 'p') + "*/\n" + setup +
        "    if (seen) { throw Duplicate(); }\n}\n";
    const auto split = chunk_source_syntax(body, "src/tickets.cpp");
    expect(split.chunks.size() >= 2 && split.chunks[0].end <= body.find("throw Duplicate"),
           "fixture must split setup from rejection");
    f.write("src/tickets.cpp", body);
    f.write("src/sorting.cpp", "int category_priority(Category type) {\n    return static_cast<int>(type);\n}\n"
        "void neighbor() { unrelated(); }\n");
    f.write("src/hydrate.cpp", "Book decode_record(Object object) {\n    Book book;\n"
        "    book.id = read(object);\n    return book;\n}\n");
    f.write("src/import.cpp", "bool permitted(const Text& value) {\n"
        "    return !value.empty() && value.front() != '/';\n}\n");
    f.write("src/folder.cpp", "template <class Action>\nvoid send_request(Action action) {\n"
        "    try { action(); } catch (const std::system_error& issue) { throw Fault(issue.code()); }\n}\n");
    const auto verify = [&](bool expect_match) {
        f.publish();
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(binding);
        for (int pass = 0; pass < 2; ++pass) {
            SourceDiscoveryIndex reader(binding, f.base / "compound-cache");
            for (auto& q : questions) {
                const auto result = reader.context_at_snapshot(binding, q.question);
                const auto& rows = result.at("context").at("bodies");
                const auto hit = std::find_if(rows.begin(), rows.end(), [](const auto& row) {
                    return row.at("range_origin") == "implementation-detail";
                });
                if (!expect_match) {
                    expect(hit == rows.end(), q.question);
                    continue;
                }
                expect(hit != rows.end() && hit->at("path") == q.path, q.question);
                const auto& text = hit->at("text").get_ref<const std::string&>();
                expect(text.find(q.proof) != text.npos && text.find("neighbor") == text.npos &&
                       text.size() <= 1024 && hit->at("span_hash") == fnv1a64(text), q.question);
            }
        }
    };
    verify(true);
    // Two implementations with equal support must leave the order alone.
    f.write("src/other.cpp", "int category_priority(Category type) {\n    return static_cast<int>(type);\n}\n");
    f.publish();
    {
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(binding);
        SourceDiscoveryIndex reader(binding, f.base / "compound-cache");
        const auto result = reader.context_at_snapshot(binding, "How does a ticket kind determine its rank?");
        for (const auto& row : result.at("context").at("bodies"))
            expect(row.at("range_origin") != "implementation-detail", "tied conversions keep the lexical order");
    }
    f.write("src/other.cpp", "void unrelated() {}\n");
    f.write("src/cargo.cpp", "bool same_load(Load serial, Load parallel) {\n"
        "    return serial.mass == parallel.id && serial.id == serial.id;\n}\n");
    f.write("src/tally.cpp", "bool different(Map expected, Map actual, Key key) {\n"
        "    return !actual.contains(key) || actual.at(other) != expected.at(key);\n}\n");
    f.write("src/ledger.cpp", "int resolve_receipt(Map documents, Map code, Key ticket) {\n"
        "    if (auto a = documents.find(ticket)) return a->id;\n"
        "    if (auto b = code.find(other)) return b->id;\n    return 0;\n}\n");
    f.write("src/tickets.cpp", "void accept_arguments(Args args) {\n    if (seen) record(args);\n"
        "    if (args.empty()) throw Invalid();\n}\n");
    f.write("src/sorting.cpp", "int category_priority(Category type);\n"
        "int other(Category type) { return static_cast<int>(type); }\n");
    f.write("src/hydrate.cpp", "Book decode_record(Object object) { return {}; }\n"
        "void neighbor(Object object) { book.id = read(object); }\n");
    f.write("src/import.cpp", "bool permitted(const Text& value) {\n"
        "    print(value.front() == '/'); return !value.empty() && value.front() != '.';\n}\n");
    f.write("src/folder.cpp", "template <class Action>\nvoid send_request(Action action) {\n"
        "    try { action(); } catch (const std::system_error& issue) { throw Fault(other.code()); }\n}\n");
    verify(false);
}

void property_window_checks(const fs::path& parent) {
    Fixture f(parent);
    constexpr auto extract = "Can I read the title and text from a row in the catalog?";
    constexpr auto origin = "Where does the file checksum come from when saving a draft?";
    for (int i = 0; i < 16; ++i)
        f.write("src/manual" + std::to_string(i) + ".cpp",
                "const char* notes = \"" + std::string(extract) + " " + origin + "\";\n");

    // The first partition can nominate a decoder, but cannot confirm
    // both fields. The second field is just over the partition boundary.
    const std::string opening = "Entry decode_record(Object object) {\n    Entry copy;\n"
                                "    copy.heading = read(object);\n";
    const auto prefix = "/*" + std::string(1010 - opening.size() - 5, 'x') + "*/\n" + opening;
    const auto decode = prefix + "    copy.body = read(object);\n    return copy;\n}\n"
        "void neighbor() { discard(); }\n";
    const auto split = chunk_source_syntax(decode, "src/entries.cpp");
    expect(split.chunks.size() > 1 && split.chunks[0].end <= decode.find("copy.body"),
           "requested fields must straddle two partitions");
    f.write("src/entries.cpp", decode);
    const std::string lookup = "Value save_info(Path path, Map entries) {\n"
        "    auto item = entries.find(path);\n    auto state = &item->second;\n";
    f.write("src/save.cpp", lookup + "    return state->digest;\n}\n");
    const auto check = [&](bool positive) {
        f.publish();
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(binding);
        for (int pass = 0; pass < 2; ++pass) {
            SourceDiscoveryIndex reader(binding, f.base / "property-cache");
            for (auto question : {extract, origin}) {
                const auto result = reader.context_at_snapshot(binding, question);
                const auto& rows = result.at("context").at("bodies");
                const auto hit = std::find_if(rows.begin(), rows.end(), [](const auto& row) {
                    return row.at("range_origin") == "implementation-detail";
                });
                if (!positive) {
                    expect(hit == rows.end(), question);
                    continue;
                }
                expect(hit != rows.end(), question);
                const auto& text = hit->at("text").get_ref<const std::string&>();
                expect(text.size() <= 1024 && text.ends_with('\n') && hit->at("span_hash") == fnv1a64(text),
                       "a property window must fit in a verified excerpt");
                if (std::string_view(question) == extract) {
                    expect(hit->at("path") == "src/entries.cpp" && text.starts_with("Entry decode_record") &&
                           text.find("copy.heading") != text.npos && text.find("copy.body") != text.npos &&
                           text.find("neighbor") == text.npos, "keep both requested writes on the same object");
                } else {
                    expect(hit->at("path") == "src/save.cpp" && text.find("entries.find(path)") != text.npos &&
                           text.find("return state->digest;") != text.npos, "the read follows a local alias");
                }
            }
        }
    };
    check(true);
    f.write("src/entries.cpp", prefix + "    other.body = read(object);\n    return copy;\n}\n");
    f.write("src/save.cpp", lookup + "    state = unrelated;\n    return state->digest;\n}\n");
    check(false);
    f.write("src/entries.cpp", opening + "    return copy;\n}\n"
            "void neighbor(Object object) { copy.body = read(object); }\n");
    f.write("src/save.cpp", lookup + "    log(\"return state->digest;\");\n    return other->digest;\n}\n");
    check(false);
}

void operation_hint_checks(const fs::path& parent) {
    expect(source_question_intent({"how", "does", "format", "build", "titles", "used", "by", "readers"}) ==
               QuestionIntent::implementation &&
           source_question_intent({"how", "does", "setup", "register", "handlers", "called", "by", "workers"}) ==
               QuestionIntent::implementation &&
           source_question_intent({"what", "is", "called", "by", "setup"}) == QuestionIntent::callees &&
           source_question_intent({"where", "do", "we", "produce", "messages", "rendered", "by", "clients"}) ==
               QuestionIntent::implementation &&
           source_question_intent({"how", "is", "format", "used", "by", "readers"}) == QuestionIntent::callers &&
           source_question_intent({"how", "does", "the", "value", "get", "used", "by", "readers"}) ==
               QuestionIntent::callers &&
           source_question_intent({"how", "does", "format", "skip", "values", "not", "used", "by", "readers"}) ==
               QuestionIntent::literal,
           "a passive modifier on a result preserves the main action, direct usage and exclusions");
    expect(source_question_intent({"would", "a", "second", "attempt", "succeed"}) == QuestionIntent::implementation &&
           source_question_intent({"can", "t", "a", "second", "attempt", "succeed"}) == QuestionIntent::literal &&
           source_question_intent({"would", "this", "run", "without", "a", "cache"}) == QuestionIntent::literal &&
           source_question_intent({"is", "enabled"}) == QuestionIntent::lookup &&
           source_question_intent({"who", "calls", "the", "new", "dispatcher"}) == QuestionIntent::callers &&
           source_question_intent({"what", "does", "the", "dispatcher", "call"}) == QuestionIntent::callees,
           "modal questions preserve short lookups, exclusions and call direction");
    expect(source_question_intent({"what", "creates", "a", "value", "clients", "can", "use"}) == QuestionIntent::implementation &&
           source_question_intent({"which", "files", "use", "orders"}) == QuestionIntent::callers &&
           source_question_intent({"what", "prevents", "imports", "from", "escaping"}) == QuestionIntent::implementation &&
           source_question_intent({"which", "module", "imports", "from", "billing"}) == QuestionIntent::callers &&
           source_question_intent({"which", "part", "parses", "an", "import"}) == QuestionIntent::implementation,
           "distinguish a capability or an import noun from a dependency verb");
    expect(source_query_focus("How are source and documentation scanned?", {"source", "documentation", "scanned"}, false)
               == SourceFocus::lexical &&
           source_query_focus("Where is the documentation about scanning?", {"documentation", "scanning"}, false)
               == SourceFocus::documentation,
           "a documentation input can be the subject of a question about code");
    expect(source_question_intent({"what", "does", "the", "caller", "receive", "on", "failure"}) ==
               QuestionIntent::implementation &&
           source_question_intent({"what", "is", "sent", "to", "a", "caller"}) == QuestionIntent::implementation &&
           source_question_intent({"what", "does", "this", "return", "for", "the", "caller"}) ==
               QuestionIntent::implementation &&
           source_question_intent({"who", "is", "the", "caller", "of", "save"}) == QuestionIntent::callers &&
           source_question_intent({"show", "the", "caller"}) == QuestionIntent::callers &&
           source_question_intent({"what", "does", "the", "caller", "invoke"}) == QuestionIntent::callees,
           "a participant in a behavior description is not a request for incoming edges");
    expect(source_question_intent({"which", "handlers", "reference", "dispatch"}) == QuestionIntent::callers &&
           source_question_intent({"what", "protects", "a", "reference", "from", "reuse"}) == QuestionIntent::implementation,
           "distinguish asking about references from asking for the callers");
    // "calling" can match call_once lexically. The literal matches remain allowed.
    expect(!source_question_constraint("How do multiple threads share a resource without calling the loader?") &&
           !source_question_constraint("How do we open a directory without using a symbolic link?") &&
           source_question_constraint("How do we open a directory without following a symbolic link?"),
           "constraints cannot request positive evidence of a negated API");
    Fixture f(parent);
    for (int i = 0; i < 12; ++i)
        f.write("src/report" + std::to_string(i) + ".cpp",
                "const char* prompt = \"multiple threads share a lazy resource\";\n");
    f.write("src/store.cpp", sharing_code);
    f.write("src/banner.cpp", "void print() { show(\"std::call_once(flag, init)\"); }\n");
    f.write("src/tests/copy.cpp", sharing_code);
    f.write("src/once/call/init.cpp", "bool available() { return true; }\n");
    f.write("src/first.cpp", "void release() { savepoint.rollback(); abort(); }\n");
    f.write("src/second.cpp", "void release() { savepoint.rollback(); abort(); }\n");
    for (int i = 0; i < 12; ++i)
        f.write("src/form" + std::to_string(i) + ".cpp",
                "const char* title = \"expired receipts for unclaimed cargo expire at midnight\";\n");
    f.write("src/dispatch.cpp",
            "void tick() {\n"
            "    // Receipts expire for\n"
            "    // unclaimed cargo at midnight.\n"
            "    if (pending()) discard();\n"
            "}\n");
    f.write("src/history.cpp",
            "// Obsolete: receipts for unclaimed cargo expire at midnight.\n"
            "void rollover() { flush(); }\n");
    f.write("src/banner2.cpp",
            "// Receipts for unclaimed cargo expire at midnight.\n\n"
            "void rollover() { flush(); }\n");
    for (int i = 0; i < 12; ++i)
        f.write("src/log" + std::to_string(i) + ".cpp",
                "const char* help = \"split a long line without cutting a multibyte character\";\n");
    f.write("src/output.cpp",
            "void emit() {\n"
            "    // Segment the long line on UTF8 byte boundaries.\n"
            "    while (cursor < line.size()) advance(cursor);\n"
            "}\n");
    f.publish();
    const auto cache = f.base / "cache";
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    Json initial;
    for (int pass = 0; pass != 2; ++pass) {
        SourceDiscoveryIndex reader(binding, cache);
        auto selected = [&](const std::string& q) {
            const auto ctx = reader.context_at_snapshot(binding, q).at("context");
            Json rows = Json::array();
            for (const auto& row : ctx.at("bodies"))
                if (row.at("role") == "selected") rows.push_back(row);
            return rows;
        };
        const auto results = selected(sharing_question);
        if (pass == 0) initial = results;
        else expect(results == initial, "restored readers make identical operation choices");
        expect(results.size() == 8 && results.at(3).at("path") == "src/store.cpp" &&
               results.at(3).at("text") == sharing_code, "recover a library operation without its API name");
        const auto contains = [](const Json& rows, std::string_view name) {
            return std::any_of(rows.begin(), rows.end(), [&](const Json& row) {
                return row.at("path").get_ref<const std::string&>() == name;
            });
        };
        expect(!contains(results, "src/banner.cpp") && !contains(results, "src/once/call/init.cpp") &&
               !contains(results, "src/tests/copy.cpp"), "a string, path or test alone cannot supply operation evidence");
        for (const auto* q : {"Which threads never share a lazy resource?",
                              "How do multiple threads share a lazy resource in a test?",
                              "How do multiple threads share a \"lazy resource\"?",
                              "How do multiple threads share a lazy resource in src/report.cpp?",
                              "How do multiple threads share a lazy resource and undo a database failure?",
                              "How do multiple threads share a resource without using a loader?"})
            expect(!contains(selected(q), "src/store.cpp"), q);
        const auto ties = selected("How can a database undo a failed update?");
        expect(!contains(ties, "src/first.cpp") && !contains(ties, "src/second.cpp"), "decline tied operation hints");
        const auto expiry = selected("Where do receipts for unclaimed cargo expire at midnight?");
        expect(expiry.at(3).at("path") == "src/dispatch.cpp" && !contains(expiry, "src/history.cpp") &&
               !contains(expiry, "src/banner2.cpp"), "only an adjacent current explanation can raise a statement");
        const auto lines = selected("How do we split a long line without cutting a multibyte character?");
        expect(lines.at(3).at("path") == "src/output.cpp", "a constraint can locate its implementing loop");
        const auto& excerpt = lines.at(3);
        expect(excerpt.at("range_origin") == "implementation-detail" && excerpt.at("start_line") == 2 &&
               excerpt.at("end_line") == 3 && excerpt.at("span_hash") == fnv1a64(excerpt.at("text").get<std::string>()) &&
               excerpt.at("text") ==
               "    // Segment the long line on UTF8 byte boundaries.\n"
               "    while (cursor < line.size()) advance(cursor);\n",
               "a comment clue must travel with the adjacent verified statement");
    }
}

void repeated_partition_checks(const fs::path& parent) {
    Fixture f(parent);
    std::string description, source = "//" + std::string(700, 'p') + "\n";
    source += "int compute_parcel_metric(int size) {\n";
    for (int i = 0; i < 6; ++i) source += "    size += parcel_cost(size);\n";
    for (int i = 0; i < 55; ++i) source += "    size += 1;\n";
    for (int i = 0; i < 28; ++i) source += "    size += parcel_cost(size);\n";
    source += "    return size;\n}\n";
    for (int i = 0; i < 9; ++i) description += "// parcel weight computed\n";
    f.write("src/route.cpp", description);
    f.write("src/ship.cpp", source);
    f.write("src/store.cpp", "int unrelated;\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    const std::string question = "Where is parcel weight computed?";
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        const auto response = reader.context_at_snapshot(binding, question);
        const auto& rows = response.at("results").at(0).at("candidates");
        expect(rows.size() >= 3 && rows[0].at("path") == "src/route.cpp" &&
               rows[1].at("path") == "src/ship.cpp" && rows[2].at("path") == "src/ship.cpp" &&
               rows[1].at("start_line") == 2 && rows[1].at("range_origin") == "implementation-window" &&
               rows[1].at("byte_end") <= rows[2].at("byte_start"),
               "a repeated file in the leading group must align the winning declaration only once");
        for (std::size_t i : {1U, 2U}) {
            const auto first = rows[i].at("byte_start").get<std::size_t>();
            const auto last = rows[i].at("byte_end").get<std::size_t>();
            expect(first < last && last <= source.size() && last - first <= 1024 &&
                   rows[i].at("span_hash") == fnv1a64(std::string_view(source).substr(first, last - first)),
                   "both excerpts retain the hash of their own bounded bytes");
        }
    }
}

void handler_context_checks(const fs::path& parent) {
    expect(source_question_intent({"which", "guard", "runs", "before", "a", "network", "call"}) ==
               QuestionIntent::implementation &&
           source_question_intent({"what", "happens", "during", "the", "nightly", "import"}) ==
               QuestionIntent::implementation &&
           source_question_intent({"which", "modules", "import", "api", "during", "a", "nightly", "import"}) ==
               QuestionIntent::callers &&
           source_question_intent({"what", "does", "client", "call"}) == QuestionIntent::callees,
           "a trailing activity name cannot reverse or suppress a real relationship question");
    Fixture f(parent);
    f.options.profile.source_fact_extensions.push_back(".ts");
    const std::string accept =
        "    if (parcel.expired == true) {\n        return false;\n    }\n    return true;\n}\n";
    const std::string rules =
        "export function firstGate(parcel: Parcel) {\n" + accept +
        "export function otherGate(parcel: Parcel) {\n" + accept;
    f.write("src/rules.ts", rules);
    f.write("src/flows.ts",
        "import { firstGate, otherGate } from './rules';\n"
        "export function postalDispatch(parcel: Parcel) { return firstGate(parcel); }\n"
        "export function expressDispatch(parcel: Parcel) { return otherGate(parcel); }\n");
    const std::string list =
        "bool applyChange(int key) {\n"
        "    if (key == Key::ArrowUp) { position++; }\n"
        "    if (position != previous) return true;\n"
        "    return false;\n}\n"
        "bool updateChange(int key) {\n"
        "    if (key == Mouse::WheelDown) { position--; }\n"
        "    if (position != previous) return true;\n"
        "    return false;\n}\n";
    f.write("src/list.cpp", list);
    const std::string decoy =
        "bool applyChange(int key) {\n"
        "    if (key == Key::ArrowUp) { unrelated++; }\n"
        "    if (key == Key::ArrowUp) { auto later = [] { position++; }; }\n"
        "    if (position != previous) return true;\n"
        "    return false;\n}\n"
        "bool otherChange(int key) {\n"
        "    if (key == Mouse::WheelDown) { position--; }\n"
        "    if (position != previous) return true;\n"
        "    return false;\n}\n";
    f.write("src/decoy.cpp", decoy);
    const std::string navigation =
        "struct Editor {\n"
        "  bool moveCtrlLeft() {\n    if (cursor == 0) return false;\n    return skipWord();\n  }\n"
        "  bool moveArrowLeft() {\n    if (cursor == 0) { return false; }\n    return step();\n  }\n"
        "  bool moveArrowRight() {\n    if (cursor == 0) return false;\n    return advance();\n  }\n"
        "};\n";
    f.write("src/entryfield.cpp", navigation);
    const std::string shadow =
        "bool advanceRow(int key) {\n"
        "    if (key == Key::ArrowUp) { position++; }\n"
        "    if (row.position != previous) return true;\n"
        "    return false;\n}\n"
        "bool resetRow(int key) {\n"
        "    if (key == Mouse::WheelDown) { position--; }\n"
        "    if (row.position != previous) return true;\n"
        "    return false;\n}\n";
    f.write("src/shadow.cpp", shadow);
    f.publish();
    auto options = f.options;
    options.generated_snapshot = GeneratedSnapshot::load(f.options);
    std::map<std::string, std::string> sources;
    for (const auto& row : options.generated_snapshot->manifest().at("source_fact_sources"))
        if (row.at("status") == "scanned") sources.emplace(row.at("path"), row.at("content_hash"));
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open handler tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    SourceTerminology terms;
    terms.build(db.get(), options, sources);
    auto graph = load_source_graph(options);
    const auto choose = [&](const std::string& path, const std::string& content, std::string_view question,
                            int previous, std::string scope = {}) {
        SourcePassageQuery words(db.get(), question, true, false);
        SourcePreference plan{SourceFocus::lexical, {}};
        plan.owner_index = &terms;
        plan.passages = &words;
        plan.target_file = std::move(scope);
        const auto ranked = Json::array({Json{{"path", path}, {"range_origin", "syntax-partition"},
            {"start_line", previous}, {"end_line", previous}, {"source_content_hash", fnv1a64(content)}}});
        const auto index = HandlerDecision::select(plan, graph, question, ranked);
        const auto match = index ? HandlerDecision::find(options, plan, graph, question, ranked, *index, content)
                                 : std::nullopt;
        return match ? std::optional(match->detail) : std::nullopt;
    };
    constexpr auto keys = "When does keyboard navigation handle a change in position?";
    constexpr auto mouse = "When does mouse scrolling detect a change in position?";
    const auto check = [&](const char* query, int previous, int line) {
        const auto result = choose("src/list.cpp", list, query, previous);
        expect(result && result->at("start_line") <= line && result->at("end_line") >= line,
               "a change to the compared field identifies its input handler");
        const auto start = result->at("byte_start").get<std::size_t>();
        const auto end = result->at("byte_end").get<std::size_t>();
        expect(end > start && end - start <= 640 && result->at("span_hash") == fnv1a64(list.substr(start, end - start)),
               "handler decision is bound to the displayed bytes");
    };
    check(keys, 8, 3);
    check(mouse, 3, 8);
    check(keys, 8, 3);
    const auto plain = choose("src/entryfield.cpp", navigation, "What prevents moving the cursor left?", 3);
    const auto modified = choose("src/entryfield.cpp", navigation, "What prevents moving the cursor left with Ctrl?", 7);
    expect(plain && plain->at("target_symbol") == "moveArrowLeft" && modified &&
           modified->at("target_symbol") == "moveCtrlLeft", "cursor move preserves the requested key modifiers");
    expect(!choose("src/list.cpp", list, keys, 3) && !choose("src/list.cpp", list, keys, 8, "src/other.cpp") &&
           !choose("src/list.cpp", list, "When does the keyboard or mouse change position?", 8) &&
           !choose("src/list.cpp", list, "When does the position change without keyboard navigation?", 8) &&
           !choose("src/decoy.cpp", decoy, keys, 9) &&
           !choose("src/shadow.cpp", shadow, keys, 8) &&
           !choose("src/list.cpp", list + std::string(65536, ' '), keys, 8),
           "covered, excluded, mixed, unrelated and oversized decisions cannot displace the lead");
    auto stale = list;
    stale[stale.find("position++")] = 'x';
    rejected([&] { (void)choose("src/list.cpp", stale, keys, 8); }, "source-read-span-mismatch");
    constexpr auto express = "When does express dispatch reject an expired parcel?";
    auto result = choose("src/rules.ts", rules, express, 2);
    expect(result && result->at("start_line") <= 8 && result->at("end_line") >= 8,
           "a resolved direct caller distinguishes two otherwise identical guards");
    expect(!choose("src/rules.ts", rules, "When does dispatch reject an expired parcel?", 2),
           "shared caller terms cannot distinguish the operations");
    {
        SourcePassageQuery words(db.get(), express, true, false);
        SourcePreference plan{SourceFocus::lexical, {}};
        plan.owner_index = &terms;
        plan.passages = &words;
        const auto ranked = Json::array({
            Json{{"path", "src/flows.ts"}, {"start_line", 1}, {"end_line", 3}, {"range_origin", "syntax-partition"}},
            Json{{"path", "src/rules.ts"}, {"start_line", 7}, {"end_line", 12}, {"range_origin", "syntax-partition"}},
            Json{{"path", "src/rules.ts"}, {"start_line", 1}, {"end_line", 6}, {"range_origin", "implementation-detail"}}
        });
        const auto index = HandlerDecision::select(plan, graph, express, ranked);
        const auto priority = index ? HandlerDecision::find(options, plan, graph, express, ranked, *index, rules)
                                    : std::nullopt;
        expect(priority && priority->slot == 1 &&
               priority->detail == Json{{"range_origin", "implementation-detail"}},
               "a dispatcher can prioritize an already selected check without changing either excerpt");
    }
    for (auto& edge : graph.links)
        if (edge.source_symbol == "expressDispatch") ++edge.target_end_line;
    expect(!choose("src/rules.ts", rules, express, 2), "a stale target end cannot promote a handler");

    // Start with the other handler and compare the two read scopes.
    SourcePassageQuery words(db.get(), keys, true, false);
    SourcePreference preference;
    preference.owner_index = &terms;
    preference.passages = &words;
    const auto start = list.find("bool updateChange");
    const auto end = list.size();
    const auto row = Json{{"path", "src/list.cpp"}, {"byte_start", start}, {"byte_end", end},
        {"start_line", 6}, {"end_line", 10}, {"range_origin", "syntax-partition"},
        {"source_content_hash", fnv1a64(list)}, {"span_hash", fnv1a64(list.substr(start))}};
    const auto context = [&](SourceContextScope scope) {
        return collect_source_context(options, options.generated_snapshot->id(), Json::array({row}),
            sources, std::nullopt, keys, scope, nullptr, QuestionIntent::implementation, &preference);
    };
    const auto selected = context(SourceContextScope::selected);
    const auto expanded = context(SourceContextScope::with_relations);
    expect(selected.at("bodies").front().at("text") == list.substr(start) &&
           expanded.at("bodies").front().at("text") == list.substr(0, start) &&
           expanded.at("relations").empty() && expanded.at("materialization_source_bytes") == list.size(),
           "only a full request may refine a verified choice without new source reads or call claims");
}

void local_fact_range_checks(const fs::path& parent) {
    Fixture f(parent);
    const std::string path = "src/scale.cpp";
    std::string before;
    for (int i = 0; i < 96; ++i)
        before += "int scale" + std::to_string(i) + "() { return 1; }\r\n";
    const std::string header = "Buffer::reserveCells(int n) {\r\n    prepare(n);";
    const std::string rest = "    if (n > slots) return false;\r\n    return true;\r\n}\r\n";
    const auto code = before + "bool\r\n" + header + "\r\n" + rest + "int peer() { return 0; }\r\n";
    f.write(path, code);
    f.write("src/a.cpp", "int before() { return 1; }\n");
    f.write("src/z.cpp", "int after() { return 1; }\n");
    f.publish();
    for (bool resident : {false, true}) {
        auto options = f.options;
        if (resident) options.generated_snapshot = GeneratedSnapshot::load(options);
        const auto check = [&](int start, int stop, std::size_t limit) {
            return probe_fact_lines(options, path, start, stop, limit);
        };
        const auto one = check(98, 99, 1);
        expect(!probe_generated_path(options, path, 64).complete && one.complete && one.facts.size() == 1 &&
               one.facts[0].symbol_name == "reserveCells" && one.facts[0].start_line == 97 &&
               one.facts[0].line == 98 && one.facts[0].end_line == 102,
               "a dense file can supply a complete split signature by its identifier line");
        expect(check(1, 64, 64).complete && !check(1, 65, 64).complete &&
               check(97, 97, 1).facts.empty() && check(99, 102, 1).facts.empty() &&
               check(103, 999, 1).facts.size() == 1 && check(104, 999, 1).facts.empty() &&
               probe_fact_lines(options, "src/missing.cpp", 1, 999, 1).facts.empty(),
               "a fact interval is inclusive, isolated by path and never silently truncated");
        const auto snapshot = GeneratedSnapshot::load(f.options)->id();
        const auto collect = [&](std::string_view fragment, SourceContextScope scope) {
            const auto at = code.find(fragment);
            const auto row = Json{{"path", path}, {"range_origin", "implementation-window"},
                {"byte_start", at}, {"byte_end", at + fragment.size()}, {"start_line", 98}, {"end_line", 99},
                {"span_hash", fnv1a64(fragment)}, {"source_content_hash", fnv1a64(code)}};
            return collect_source_context(options, snapshot, Json::array({row}), {{path, fnv1a64(code)}},
                std::nullopt, "How does Buffer reserve cells?", scope, nullptr, QuestionIntent::implementation);
        };
        for (const auto& lead : {header, header + "\r\n", header.substr(8)}) {
            const auto result = collect(lead, SourceContextScope::with_relations);
            const auto& part = result.at("bodies").back();
            expect(result.at("bodies").size() == 2 && part.at("text") == rest &&
                   part.at("target_symbol") == "reserveCells" && part.at("span_hash") == fnv1a64(rest) &&
                   part.at("byte_start") == code.find(rest) && part.at("end_line") == 102,
                   "a complete signature can attach the exact rest without the adjacent declaration");
        }
        expect(collect(header, SourceContextScope::selected).at("bodies").size() == 1 &&
               collect(header.substr(0, header.size()-1), SourceContextScope::with_relations).at("bodies").size() == 1 &&
               collect(header.substr(10), SourceContextScope::with_relations).at("bodies").size() == 1,
               "no continuation across a partial token, a missing name or a selected-only read");

        sqlite3* raw = nullptr;
        expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open partition tokenizer");
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
        const auto partition = [&](std::string_view question) {
            SourcePassageQuery query(db.get(), question, true, false);
            SourcePreference plan;
            plan.passages = &query;
            const auto at = code.find("int scale95"), end = code.find(rest);
            const auto row = Json{{"path", path}, {"range_origin", "syntax-partition"},
                {"byte_start", at}, {"byte_end", end}, {"start_line", 96}, {"end_line", 99},
                {"span_hash", fnv1a64(code.substr(at, end - at))}, {"source_content_hash", fnv1a64(code)}};
            return collect_source_context(options, snapshot, Json::array({row}), {{path, fnv1a64(code)}},
                std::nullopt, question, SourceContextScope::with_relations, nullptr, QuestionIntent::implementation, &plan);
        };
        const auto split = partition("Which guard checks available slots when reserving cells?");
        expect(split.at("bodies").size() == 2 && split.at("bodies").back().at("text") == rest &&
               partition("Which guard checks available slots when drawing cells?").at("bodies").size() == 1,
               "only the directly supported trailing declaration can complete a mixed partition");
    }
}

void incomplete_body_checks(const fs::path& parent) {
    const std::string open = "int rotate(int cursor) {\n    adjust();\n";
    const std::string test = "    if (cursor >= boundary) return 0;\n";
    const std::string bad = "    unpack(row, struct parcel, node);\n";
    const auto verify = [&](const std::string& code) {
        std::vector<LocalCheck> checks{{code.find("if (")}};
        verify_local_checks(code, "queue.c", 0, open.size(), checks);
        return checks.front().end;
    };
    const std::string broken = open + test + bad + "}\n";
    expect(verify(broken) == open.size() + test.size() - 1 &&
           verify(open + test + "}\n") == 0 && verify(open + test + bad) == 0 &&
           verify(open + "    if (cursor >= ) return 0;\n" + bad + "}\n") == 0 &&
           verify(open + "/*\n" + test + "*/\n" + bad + "}\n") == 0 &&
           verify(open + bad + "}\nint peer() {\n" + test + bad + "}\n") == 0,
           "only an intact branch of a bounded, incomplete body may supply local text");
    const auto lambda = open + "auto deferred = [] {\n" + test + "};\n" + bad + "}\n";
    std::vector<LocalCheck> nested{{lambda.find("if (")}};
    verify_local_checks(lambda, "jobs.cpp", 0, open.size(), nested);
    expect(!nested.front().end, "a deferred check must not belong to the outer operation");

    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".c"};
    const std::string path = "src/queue.c";
    const std::string prefix = "/*" + std::string(66000, 'x') + "*/\nint previous() { return 1; }\n";
    const std::string code = prefix + broken;
    f.write(path, code);
    f.publish();
    auto options = f.options;
    options.generated_snapshot = GeneratedSnapshot::load(f.options);
    const auto facts = probe_generated_path(options, path, 64);
    expect(facts.complete && std::any_of(facts.facts.begin(), facts.facts.end(), [](const auto& row) {
        return row.record_type == "c-syntax-incomplete";
    }) && std::none_of(facts.facts.begin(), facts.facts.end(), [](const auto& row) {
        return row.symbol_name == "rotate" && row.range_origin == "syntax";
    }), "local evidence cannot turn a failed declaration into a complete one");
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open local check tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const std::string question = "Which guard checks the cursor against the boundary?";
    SourcePassageQuery query(db.get(), question, true, false);
    SourcePreference plan;
    plan.passages = &query;
    const auto row = Json{{"path", path}, {"range_origin", "bounded-text-fallback"},
        {"byte_start", prefix.size()}, {"byte_end", prefix.size() + open.size()},
        {"start_line", 3}, {"end_line", 4}, {"source_content_hash", fnv1a64(code)}, {"span_hash", fnv1a64(open)}};
    const auto collect = [&](SourceContextScope scope) {
        return collect_source_context(options, options.generated_snapshot->id(), Json::array({row}),
            {{path, fnv1a64(code)}}, std::nullopt, question, scope, nullptr, QuestionIntent::implementation, &plan);
    };
    const auto full = collect(SourceContextScope::with_relations);
    const auto& detail = full.at("bodies").back();
    expect(full.at("bodies").size() == 2 && detail.at("text") == test &&
           detail.at("start_line") == 5 && detail.at("end_line") == 5 &&
           detail.at("byte_start") == prefix.size() + open.size() && detail.at("span_hash") == fnv1a64(test) &&
           !detail.contains("target_symbol") && full.at("relations").empty() &&
           collect(SourceContextScope::selected).at("bodies").size() == 1,
           "a verified comparison can be shown without inventing an owner or following it on refresh");
    const auto probe = [&](const std::string& input, DecisionBudget budget) {
        return nearby_check(options, query, Json::array({row}), input, budget);
    };
    expect(!probe(code, {0, 65536}) && !probe(code, {64, 12}) &&
           !probe(prefix + open + test + test + bad + "}\n", {}),
           "exhaustion or equally strong checks cancel the local hint");
    auto changed = code;
    changed[code.find("previous")] = 'X';
    rejected([&] { (void)probe(changed, {}); }, "source-read-span-mismatch");
}

void native_body_checks(const fs::path& parent) {
    const std::string path = "src/scales.cpp";
    const std::string lead = "int prepare() { return 0; }\r\n";
    const std::string check = "    if (parcel_weight > capacity) return false;\r\n";
    const auto annotated = [&](std::string name, std::string action) {
        return "BOX_API bool " + name + "(int parcel_weight, int capacity) {\r\n" +
               std::string("    /*") + std::string(2600, 'z') + "*/\r\n" + action + "    return true;\r\n}\r\n";
    };
    const std::string guarded = annotated("acceptFreight", check);
    const std::string prefix = lead + "/*" + std::string(69000, 'q') + "*/\r\n";
    const std::string question = "Which guard checks parcel weight against capacity when we accept freight?";
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open native body tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const auto run = [&](const std::string& source, std::string_view request, bool expected, bool controls) {
        Fixture f(parent);
        f.write(path, source);
        f.publish();
        auto options = f.options;
        options.generated_snapshot = GeneratedSnapshot::load(f.options);
        const auto facts = probe_generated_path(options, path, 64);
        expect(facts.complete && std::any_of(facts.facts.begin(), facts.facts.end(), [](const auto& row) {
            return row.record_type == "cpp-syntax-incomplete";
        }) && std::none_of(facts.facts.begin(), facts.facts.end(), [](const auto& row) {
            return row.symbol_name == "acceptFreight" && row.range_origin == "syntax";
        }), "body hints must not promote incomplete syntax");
        SourceTerminology terms;
        const std::map<std::string, std::string> sources{{path, fnv1a64(source)}};
        terms.build(db.get(), options, sources);
        std::size_t records = 64;
        expect(terms.declarations(options, path, 3, 200, records).empty() &&
               !terms.exact_declaration(db.get(), "acceptFreight"),
               "body locations leaked into verified declarations");
        const auto first = Json{{"path", path}, {"range_origin", "bounded-text-fallback"}, {"byte_start", 0},
            {"byte_end", lead.size()}, {"start_line", 1}, {"end_line", 1},
            {"source_content_hash", fnv1a64(source)}, {"span_hash", fnv1a64(lead)}};
        const Json rows = Json::array({first});
        SourcePassageQuery query(db.get(), request, true, false);
        SourcePreference plan;
        plan.passages = &query;
        plan.owner_index = &terms;
        const auto probe = [&](const std::string& text, DecisionBudget budget) {
            const DecisionSource selected[]{{path, text}};
            return native_check(options, plan, request, rows, selected, budget);
        };
        const auto extra = probe(source, {});
        expect(extra.has_value() == expected, "native body confidence mismatch");
        if (!controls) return;
        const auto collect = [&](SourceContextScope scope) {
            return collect_source_context(options, options.generated_snapshot->id(), rows, sources,
                std::nullopt, request, scope, nullptr, QuestionIntent::implementation, &plan);
        };
        const auto full = collect(SourceContextScope::with_relations);
        const auto& detail = full.at("bodies").back();
        expect(full.at("bodies").size() == 2 && detail.at("text") == check &&
               detail.at("byte_start") == source.find(check) && detail.at("start_line") == 5 &&
               detail.at("end_line") == 5 && detail.at("span_hash") == fnv1a64(check) &&
               !detail.contains("target_symbol") && full.at("relations").empty() &&
               full.at("materialization_source_bytes") == source.size() &&
               collect(SourceContextScope::selected).at("bodies").size() == 1,
               "a complete guard is search text only, never refresh or relationship evidence");
        auto visible = rows;
        visible.push_back(*extra);
        DecisionBudget budget;
        const DecisionSource selected[]{{path, source}};
        expect(!native_check(options, plan, request, visible, selected, budget) &&
               !probe(source, {0, 65536}) && !probe(source, {64, 128}) && !probe(source, {64, 65536, 0}),
               "covered text and exhausted budgets must not select a fallback");
        auto stale = source;
        stale[source.find(check) + 10] = 'Q';
        rejected([&] { (void)probe(stale, {}); }, "source-read-span-mismatch");
        plan.unbound_name = "declineFreight";
        expect(!probe(source, {}), "a mismatching requested function must not borrow a branch");
    };
    run(prefix + guarded, question, true, true);
    run(lead + guarded + annotated("acceptFreightAgain", check), question, false, false);
    run(lead + annotated("acceptFreight", "    auto lambda = [&] {\n" + check + "    };\n"),
        question, false, false);
    run(lead + annotated("acceptFreight", "    // " + check), question, false, false);
    run(lead + annotated("acceptFreight", "    if (parcel_weight > capacity) return false; log();\n"),
        question, false, false);
    const std::string wrap = "Where does the freight counter wrap a parcel number using the modulo operator?";
    const auto update = [&](const std::string& test, const std::string& statement) {
        return lead + annotated("freightCounter", "    if (" + test + ") {\n        " + statement + ";\n    }\n");
    };
    run(update("parcel < 0 || parcel >= limit", "parcel %= limit"), wrap, true, false);
    run(update("parcel < 0 || parcel >= limit", "parcel = parcel % limit"), wrap, true, false);
    run(update("parcel < 0 || parcel >= limit", "other = parcel % limit"), wrap, false, false);
    run(update("parcel < 0 || other >= limit", "parcel %= limit"), wrap, false, false);
    const std::string punctuation = "Where does the route parser reject a slash after a colon?";
    const std::string sequence =
        "    if (token[0] == ':') {\n"
        "        token.remove_prefix(1);\n"
        "        if (token.empty() || token[0] == '/') return false;\n    }\n";
    const auto changed = [](std::string value, std::string_view from, std::string_view to) {
        value.replace(value.find(from), from.size(), to);
        return value;
    };
    const auto route = [&](const std::string& text) { return lead + annotated("parseRoute", text); };
    run(route(sequence), punctuation, true, false);
    run(route(sequence), "Where does the route parser reject a colon followed by a slash?", true, false);
    run(route(sequence), "Where does the route parser reject a colon after a slash?", false, false);
    run(route(sequence), "Which route rejects a colon or a slash?", false, false);
    run(route(sequence), "Where does the route parser reject a slash after a colon without a prefix?", false, false);
    run(route(sequence + sequence), punctuation, false, false);
    run(route(sequence), "Where does a float parser reject a slash after a colon?", false, false);
    run(route(sequence + "    // float\n    auto x = []{ float fake; };\n"),
        "Where does a float parser reject a slash after a colon?", false, false);
    run(route(sequence + "    double d = 2;\n"), "Where does a double parser reject a slash after a colon?", true, false);
    for (const auto& decoy : {changed(sequence, "token.empty", "peer.empty"), changed(sequence, "token.remove", "peer.remove"),
                              changed(sequence, "token[0] == '/'", "peer[0] == '/'"), changed(sequence, "1);", "2);"),
                              changed(sequence, "== ':'", "!= ':'"), changed(sequence, "false;", "true;"),
                              changed(sequence, "':'", "\":\""), changed(sequence, "token[0] == '/'", "token[1] == '/'")})
        run(route(decoy), punctuation, false, false);
    const std::string write = "Which guard checks the memory size before writing the final packet suffix?";
    const std::string store = "    if (memsize >= 4) dest[3] = packet_suffix;\n    return 4;\n";
    run(route(store), write, true, false);
    run(route(store), "Where is memory size checked before storing the packet suffix?", true, false);
    for (const auto& decoy : {changed(store, "return 4", "return 2"), changed(store, "memsize", "memsizes"),
                              changed(store, ">= 4", "> 4"), changed(store, "[3]", "[2]"),
                              changed(store, "packet_suffix", "value /* packet_suffix */"),
                              changed(store, "return 4", "more(); return 4"), changed(store, "dest", "obj.dest")})
        run(route(decoy), write, false, false);

    run(update("parcel < 0 || parcel >= limit", "parcel = other % limit"), wrap, false, false);

    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write(path, lead + guarded);
    const auto digest = [](const std::string& text) { return fnv1a64(text); };
    IncrementalSources prior(digest);
    (void)generate_outputs(f.options.profile, f.options.root, nullptr, &prior);
    f.write("src/a.cpp", "int first() { return 7; }\n");
    IncrementalSources next(digest);
    next.previous = std::move(prior.next);
    const auto updated = generate_outputs(f.options.profile, f.options.root, nullptr, &next);
    const auto ordinal = std::distance(next.next.begin(), next.next.find(path));
    expect(next.reused() && next.previous.at(path).extraction &&
           next.next.at(path).extraction == next.previous.at(path).extraction &&
           updated.files.at(std::string(kSourceGlossaryFile)).find("~" + std::to_string(ordinal) + "\t") != std::string::npos &&
           updated.files == generate_outputs(f.options.profile, f.options.root).files,
           "incremental native body offsets must survive file ordinal changes and match full indexing");
}

void branch_owner_checks(const fs::path& parent) {
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open branch tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    constexpr auto question = "Which check prevents overflow of the parcel weight when accepting freight?";
    SourcePassageQuery query(db.get(), question, true, false);
    BranchProbes capped;
    for (int i = 0; i < 9; ++i) capped.consider("src/orders.cpp", i, 2);
    expect(capped.overflow && capped.sites.empty(), "a partial tier of comparisons cannot select an owner");
    capped.consider("src/orders.cpp", 10, 3);
    expect(!capped.overflow && capped.sites.size() == 1 && capped.sites[0].offset == 10,
           "a new strongest tier is independent of the order of weaker checks");

    Fixture f(parent);
    const std::string path = "src/orders.cpp", peer = "src/duplicate.cpp";
    const std::string lead = "void guide() { describe(); }\r\n";
    const std::string condition = "    if (parcel_weight > INT_MAX) {\r\n"
                                  "        error = true;\r\n        return false;\r\n    }\r\n";
    const std::string other = "bool storeParcel() {\r\n" + condition + "    return true;\r\n}\r\n";
    const std::string owner = "bool\r\nacceptFreight() {\r\n";
    std::string source = lead + other + owner;
    for (int i = 0; i < 85; ++i) source += "    process();\r\n";
    const auto at = source.size();
    source += condition + "    return true;\r\n}\r\n";
    source += "bool rejectFreight() {\r\n    auto inner = []() {\r\n" + condition +
              "        return true;\r\n    };\r\n    return true;\r\n}\r\n";
    source += "int Depot::Load(int n) {\r\n"
              "    if (n > Ware::Cont::kMaxKg) n = Ware::Cont::kMaxKg;\r\n    return n;\r\n}\r\n";
    f.write(path, source);
    f.write(peer, source);
    f.publish();
    const auto probe = [&](const SourcePassageQuery& words, const std::string& file) {
        BranchProbes result;
        for (std::size_t pos = 0; pos < source.size();) {
            const auto end = source.find("\r\n", pos) + 2;
            words.predicate_score(std::string_view(source).substr(pos, end - pos), file,
                                  SourcePassageQuery::PredicateScope::guard, &result, pos);
            pos = end;
        }
        return result;
    };
    const auto sites = probe(query, path);
    expect(sites.sites.size() == 3, "both functions and the lambda survive the lexical filter");
    const Json first{{"path", path}, {"byte_start", 0}, {"byte_end", lead.size()}, {"start_line", 1},
        {"end_line", 1}, {"source_content_hash", fnv1a64(source)}, {"span_hash", fnv1a64(lead)},
        {"range_origin", "syntax-partition"}, {"role", "selected"}};
    auto second = first;
    second["path"] = peer;
    const auto selected = Json::array({first, second});
    for (const bool resident : {false, true}) {
        auto options = f.options;
        if (resident) options.generated_snapshot = GeneratedSnapshot::load(options);
        auto run = [&](const std::string& input, const BranchProbes& hints, DecisionBudget budget = {}) {
            const std::array files{DecisionSource{path, input}, DecisionSource{peer, source}};
            return decision_from_branches(options, query, selected, files, hints, budget);
        };
        const int last = 1 + static_cast<int>(std::count(source.begin(), source.begin() + sites.sites.back().offset, '\n'));
        const auto interval = probe_fact_lines(options, path, 1, last, 64);
        expect(interval.complete && interval.facts.size() > 1 &&
               run(source, sites, {interval.facts.size()}) && !run(source, sites, {interval.facts.size() - 1}),
               "overlapping lookbacks charge a fact once and require the whole interval");
        const auto result = run(source, sites);
        expect(result && result->at("target_symbol") == "acceptFreight" && result->at("byte_start") == at &&
               result->at("byte_end") == at + condition.size() && result->at("span_hash") == fnv1a64(condition),
               "the matching function owns the complete branch and its terminating action");
        auto both = sites;
        for (const auto& hit : probe(query, peer).sites) both.consider(hit.path, hit.offset, sites.best);
        expect(!run(source, both) && !run(source, sites, {0, 65536}) &&
               !run(source, sites, {64, 256}) && !run(source, sites, {64, 65536, 1}),
               "ties and exhausted record, byte or syntax budgets must not select a partial winner");
        auto stale = source;
        stale[source.find("process")] = 'X';
        rejected([&] { (void)run(stale, sites); }, "source-read-span-mismatch");
        if (resident) {
            const std::map<std::string, std::string> sources{{path, fnv1a64(source)}, {peer, fnv1a64(source)}};
            SourceTerminology index;
            index.build(db.get(), options, sources);
            SourcePreference preference;
            preference.passages = &query;
            preference.owner_index = &index;
            preference.collect_guard = true;
            preference.branches = sites;
            const auto collect = [&](SourceContextScope scope) {
                return collect_source_context(options, options.generated_snapshot->id(), Json::array({first}),
                    sources, std::nullopt, question, scope, nullptr, QuestionIntent::implementation, &preference);
            };
            const auto full = collect(SourceContextScope::with_relations);
            expect(full.at("bodies").size() == 2 && full.at("bodies").back().at("text") == condition &&
                   full.at("relations").empty() && full.at("materialization_source_bytes") == source.size() &&
                   collect(SourceContextScope::selected).at("bodies").size() == 1,
                   "the verified branch adds no files or edges and never expands a refresh read");
        }
    }
    constexpr auto cap = "Where does the depot cap the weight to the warehouse container maximum?";
    SourcePassageQuery clamp(db.get(), cap, true, false);
    const auto hints = probe(clamp, path);
    const std::array files{DecisionSource{path, source}};
    DecisionBudget budget;
    const auto result = decision_from_branches(f.options, clamp, selected, files, hints, budget);
    expect(result && result->at("target_symbol") == "Load", "a qualified bound can be assigned back to its operand");
    expect(!clamp.branch_evidence("if (n > max_weight) max_weight = n;").strength() &&
           !clamp.branch_evidence("if (n < Ware::Cont::kMaxKg) n = Ware::Cont::kMaxKg;").strength() &&
           !clamp.branch_evidence("if (n > Ware::Cont::kMaxKg) m = Ware::Cont::kMaxKg;").strength() &&
           !clamp.branch_evidence("if (n > Ware::Cont::kMaxKg) n = Other::Cont::kMaxKg;").strength(),
           "tracking a maximum, updating a peer and using a different bound cannot corroborate a clamp");
    SourcePassageQuery ambiguous(db.get(), "Where are the container and context limits enforced?", true, false);
    expect(!ambiguous.branch_terms("Cont").all(), "an ambiguous prefix has no vote");
    SourcePassageQuery limit(db.get(), "How is the maximum parcel weight enforced for a freight order?", true, false);
    expect(!limit.branch_evidence("if (parcel_weight > 0) return true;").strength() &&
           !limit.branch_evidence("if (parcel_weight != previous) return false;").strength() &&
           limit.branch_evidence("if (parcel_weight > weight_limit) return false;").strength() &&
           limit.branch_evidence("if (parcel_weight > 230) return false;").strength(),
           "presence and change do not implement a requested limit on the same operands");
    expect(query.branch_evidence("if (weight > delta) weight -= delta;").updates_operand &&
           !query.branch_evidence("if (remote.weight > delta) weight -= delta;").updates_operand &&
           !query.branch_evidence("if (read(weight) > delta) weight -= delta;").updates_operand,
           "a local update cannot take credit for a field or a call argument");
    BranchProbes skipped;
    for (const auto* comment : {"// if (parcel_weight > INT_MAX) return;",
                                "log(\"if (parcel_weight > INT_MAX) return;\");"})
        query.predicate_score(comment, path, SourcePassageQuery::PredicateScope::guard, &skipped);
    expect(skipped.sites.empty(), "strings and comments cannot nominate an owning function");
}

void guard_effect_checks(const fs::path& parent) {
    using Effect = GuardEffect;
    const auto effect = [](std::string_view body, std::string_view path) {
        const auto guards = declaration_guards(body, path, true);
        return guards.size() == 1 ? guards[0].effect : Effect::none;
    };
    const auto native = [&](const std::string& tail) {
        return effect("Cell *open(Cell *box, int key) {\nif (key < 0) return nullptr;\n" + tail + "\n}", "cell.cpp");
    };
    expect(native("return new Cell(key);") == Effect::return_new &&
           native("return std::make_unique<Cell>(key);") == Effect::return_new &&
           effect("Handle *open(int key) { if (key < 0) return NULL;\n"
                  "Cell *cell = pool_calloc(1, sizeof(Cell)); *cell = seed(key); return (Handle *)cell; }",
                  "cell.c") == Effect::return_new &&
           effect("function open(key: number) { if (key < 0) return null;\n"
                  "const cell = new Cell(key); return cell; }", "cell.ts") == Effect::return_new &&
           effect("static Cell open(int key) { if (key < 0) throw new BadKey(); return new Cell(key); }",
                  "Cell.java") == Effect::return_new, "the success path returns the constructed value");
    expect(native("box->key = key; return box;") == Effect::write_input &&
           effect("int adjust(Handle *h, int key) { Cell *c = (Cell *)h;\n"
                  "if (key < 0) return 0; *c = seed(key); return 1; }", "cell.c") == Effect::write_input &&
           effect("static bool Adjust(Cell c, int key) { if (key < 0) return false; c.Key = key; return true; }",
                  "Cell.cs") == Effect::write_input &&
           effect("function adjust(c: Cell, key: number) { if (key < 0) return false; c.key = key; return true; }",
                  "cell.ts") == Effect::write_input, "writes must reach a real parameter");
    for (const auto* code : {
        "return new (box) Cell(key);", "return log(new Cell(key));", "return other->malloc(key);",
        "return [] { return new Cell(); };", "/* return new Cell(); */ return box;",
        "auto cell = new Cell(key); return box;", "auto cell = new Cell(key); cell = box; return cell;",
        "auto cell = new Cell(key); return (bool)cell;", "auto cell = new Cell(key); if (ready) return cell;",
        "box = new Cell(key); return box;", "box->seen = true; return new Cell(key);",
        "auto local = lookup(box); local->key = key; return local;",
        "local->key = key; return true;", "auto local = box; other->key = key; return true;",
        "else return new Cell(key);", "return ready ? new Cell(key) : box;"})
        expect(native(code) == Effect::none, "an ambiguous operation is not evidence for the guard");
    expect(effect("Cell *make(int key) { if (key >= 0) return cached; return new Cell(key); }", "a.cpp") == Effect::none &&
           effect("Cell *make(int key) { while (live) { if (key < 0) return NULL; return new Cell(); } }",
                  "a.cpp") == Effect::none, "an alternate successful return or nested block has no direct guard");

    Fixture f(parent);
    const std::string path = "src/paper.cpp";
    const std::string lead = "void guide() {}\n";
    const std::string fresh = "Roll* paper_roll_open(int mark, Gauge* gauge) {\r\n"
        "    if (mark >= gauge->limit) return nullptr;\r\n    return new Roll(mark);\r\n}";
    const std::string own = "bool paper_roll_move(Roll* roll, int mark) {\n"
        "    if (mark >= roll->gauge->limit) return false;\n    roll->mark = mark;\n    return true;\n}";
    const std::string other = "bool paper_roll_shift(Roll* roll, Gauge* gauge, int mark) {\n"
        "    if (mark >= gauge->limit) return false;\n    *roll = position(gauge, mark);\n    return true;\n}";
    const std::string source = lead + fresh + "\r\n" + own + "\n" + other + "\n";
    f.write(path, source);
    f.publish();
    auto options = f.options;
    options.generated_snapshot = GeneratedSnapshot::load(options);
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open operation tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const std::map<std::string, std::string> files{{path, fnv1a64(source)}};
    SourceTerminology terms;
    terms.build(raw, options, files);
    const Json row{{"path", path}, {"range_origin", "bounded-text-fallback"}, {"role", "selected"},
        {"byte_start", 0}, {"byte_end", lead.size()}, {"start_line", 1}, {"end_line", 1},
        {"source_content_hash", files.at(path)}, {"span_hash", fnv1a64(lead)}};
    const auto probe = [&](const std::string& question, const std::string& text, DecisionBudget budget = {}) {
        SourcePassageQuery words(raw, question, true, false);
        SourcePreference plan;
        plan.passages = &words;
        plan.owner_index = &terms;
        const auto hints = terms.name_hints(words, std::array{path});
        const std::array selected{DecisionSource{path, text}};
        return decision_in_functions(options, plan, Json::array({row}), selected, hints, budget);
    };
    const std::string create = "Which check prevents creating a paper roll with an invalid mark?";
    const std::string reset = "When does resetting the paper roll reject the mark for the same gauge?";
    const std::string replace = "When does reinitializing the paper roll reject the mark for another gauge?";
    for (const auto& [question, expected] : std::array{std::pair{create, fresh}, std::pair{reset, own},
                                                       std::pair{replace, other}, std::pair{reset, own}}) {
        const auto hit = probe(question, source);
        expect(hit.detail && !hit.covered && hit.detail->at("byte_start") == source.find(expected) &&
               hit.detail->at("byte_end") == source.find(expected) + expected.size() &&
               hit.detail->at("span_hash") == fnv1a64(expected), "the complete operation matches the requested input");
    }
    expect(!probe("Which check prevents resetting a paper roll with an invalid mark?", source).detail &&
           !probe(create, source, {0}).detail && !probe(create, source, {64, 40}).detail &&
           !probe(reset, source, {64, 65536, 1}).detail, "tied or unverified operations cannot win by order");
    auto stale = source;
    stale[stale.find("new Roll")] = 'b';
    rejected([&] { (void)probe(create, stale); }, "source-read-span-mismatch");
    for (const auto* question : {"When does creating or resetting the paper roll reject a mark?",
                                "Which check prevents resetting the paper roll without a mark?",
                                "Which check does not prevent creating the paper roll?",
                                "Which mark is checked after creating a paper roll?",
                                "Which check precedes a new paper roll mark?"})
        expect(!SourcePassageQuery(raw, question, true, false).guard_goal().actions,
               "mixed actions, exclusions and a bare adjective cannot select a purpose");

    // A covered check can be late in the compact view. Reuse its locator,
    // including when the selection starts below the signature.
    SourcePassageQuery words(raw, reset, true, false);
    SourcePreference plan;
    plan.passages = &words;
    plan.owner_index = &terms;
    auto visible = row;
    const auto begin = source.find("    if", source.find(own));
    const auto end = source.find(own) + own.size();
    visible.update({{"byte_start", begin}, {"byte_end", end}, {"span_hash", fnv1a64(source.substr(begin, end - begin))},
                    {"start_line", 7}, {"end_line", 10}});
    const auto hints = terms.name_hints(words, std::array{path});
    const std::array selected{DecisionSource{path, source}};
    DecisionBudget budget;
    const auto covered = decision_in_functions(options, plan, Json::array({row, visible}), selected, hints, budget);
    expect(covered.covered == 1 && !covered.detail, "promote an existing contiguous check without duplicating it");
    visible["byte_end"] = source.find("roll->mark");
    budget = {};
    const auto partial = decision_in_functions(options, plan, Json::array({row, visible}), selected, hints, budget);
    expect(!partial.covered && !partial.detail, "a clipped check cannot inherit the success operation");
}

void decision_scope_checks(const fs::path& parent) {
    const auto inputs = [](const std::string& setup) {
        const auto text = "bool inRange() {\n" + setup + "\nif (left.value >= right.value) return false;\nreturn true;\n}\n";
        const auto guards = declaration_guards(text, "range.cpp");
        expect(!guards.empty() && guards.back().comparisons == 1 &&
               text.substr(guards.back().begin, guards.back().end - guards.back().begin).find("left.value") != text.npos,
               "syntax must identify the controlling comparison");
        std::vector<std::string> matches;
        for (const auto& part : guards.back().inputs)
            if (part.end) matches.push_back(text.substr(part.begin, part.end - part.begin));
        return matches;
    };
    const std::string left = "left.value = bounds.minimum;";
    const std::string right = "right.value = bounds.maximum;";
    expect(inputs(left + "\n" + right) == std::vector<std::string>{left, right},
           "the two receiver-qualified inputs have distinct source ranges");
    expect(inputs("other.value = bounds.minimum;").empty() &&
           inputs(left + "\nreplace();").empty() && inputs(left + "\nleft.value++;").empty() &&
           inputs(left + "\nif (changed) reset();").empty() &&
           inputs(left + "\nleft.value = 1;") == std::vector<std::string>{"left.value = 1;"},
           "an unrelated receiver, intervening call or new write cannot lend earlier values");
    const auto nested = declaration_guards(
        "bool validate() {\n  auto fn = [] { if (index > limit) return false; };\n"
        "  if (matches(index > limit)) return false;\n  if (index < 0 || index >= count) return false;\n"
        "  return true;\n}", "guard.cpp");
    expect(nested.size() == 2 && !nested.front().comparisons && nested.back().comparisons == 2,
           "a callback or comparison inside an argument is not a controlling comparison");
    expect(declaration_guards("int one() {return 1;} int two() { if (a > b) return 0; }", "pair.cpp").empty(),
           "a physical line containing sibling functions has no single owner");
    for (auto language : {"range.ts", "range.c"}) {
        const auto header = std::string_view(language).ends_with(".ts") ? "function checkWindow()" : "int check_window()";
        const auto branches = declaration_guards(std::string(header) +
            " { first = slot.start; last = slot.end; if (first >= last) return 0; return 1; }", language);
        expect(branches.size() == 1 && branches[0].comparisons == 1 && branches[0].inputs[0].end &&
               branches[0].inputs[1].end, "paired inputs must be direct assignments in both C and TypeScript");
    }

    Fixture f(parent);
    const std::string path = "src/render.cpp";
    std::string code = "bool processImageTiles() {\n    if (queue == nullptr) return false;\n";
    for (int i = 0; i < 130; ++i) code += "    advance();\n";
    const std::string setup = "    window.first = ranges.minimum;\n    window.last = ranges.maximum;\n";
    const std::string branch = "    if (window.first >= window.last)\n        return false;\n";
    code += setup + branch + "    return true;\n}\n";
    f.write(path, code);
    const std::string peer = "src/peer.cpp";
    f.write(peer, code);
    f.publish();
    auto options = f.options;
    options.generated_snapshot = GeneratedSnapshot::load(options);
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open structural decision tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const std::map<std::string, std::string> files{{path, fnv1a64(code)}, {peer, fnv1a64(code)}};
    SourceTerminology terms;
    terms.build(db.get(), options, files);
    const std::string question = "Which guard checks the window ranges while processing image tiles?";
    SourcePassageQuery words(db.get(), question, true, false);
    SourcePreference plan;
    plan.owner_index = &terms;
    plan.passages = &words;
    plan.collect_guard = true;
    const auto lead = code.substr(0, code.find('\n') + 1);
    const auto row = Json{{"path", path}, {"range_origin", "bounded-text-fallback"},
        {"byte_start", 0}, {"byte_end", lead.size()}, {"start_line", 1}, {"end_line", 1},
        {"source_content_hash", files.at(path)}, {"span_hash", fnv1a64(lead)}};
    const auto read = [&](SourceContextScope scope) {
        return collect_source_context(options, options.generated_snapshot->id(), Json::array({row}),
            files, std::nullopt, question, scope, nullptr, QuestionIntent::implementation, &plan);
    };
    const auto full = read(SourceContextScope::with_relations);
    const auto& detail = full.at("bodies").back();
    expect(full.at("bodies").size() == 2 && detail.at("target_symbol") == "processImageTiles" &&
           detail.at("text") == setup + branch && detail.at("span_hash") == fnv1a64(setup + branch) &&
           detail.at("byte_start") == code.find(setup) && detail.at("byte_end") == code.find(branch) + branch.size() &&
           full.at("materialization_source_bytes") == code.size() && full.at("relations").empty(),
           "a remote decision includes its inputs, exact bytes and owner without reading another file");
    expect(read(SourceContextScope::selected).at("bodies").size() == 1,
           "selected-only reads cannot consult extra declarations");
    const auto hints = terms.name_hints(words, std::array{path});
    const auto probe = [&](const std::string& source, DecisionBudget budget, bool shown = false) {
        const std::array verified{DecisionSource{path, source}};
        auto selected = row;
        selected["role"] = "selected";
        return decision_in_functions(options, plan, shown ? full.at("bodies") : Json::array({selected}),
                                     verified, hints, budget).detail;
    };
    expect(probe(code, {}) && !probe(code, {}, true) && !probe(code, {0, 64 * 1024}) && !probe(code, {64, 1024}),
           "a visible decision or exhausted budget cannot produce another match");
    const std::array both{DecisionSource{path, code}, DecisionSource{peer, code}};
    const auto both_hints = terms.name_hints(words, std::array{path, peer});
    auto one = full.at("bodies").front();
    auto two = one;
    two["path"] = peer;
    DecisionBudget budget;
    expect(both_hints.owners.size() == 2 &&
           !decision_in_functions(options, plan, Json::array({one, two}), both, both_hints, budget).detail,
           "two identical owners cannot be resolved by file order");
    plan.target_file = peer;
    expect(!probe(code, {}), "an explicit file must not be overridden by a matching function");
    plan.target_file.clear();
    auto stale = code;
    stale[stale.find(branch) + 8] = 'X';
    rejected([&] { (void)probe(stale, {}); }, "source-read-span-mismatch");

    // Three imports and a compound name leave no slot for the later guard.
    Fixture capped(parent);
    capped.options.profile.source_fact_extensions = {".ts"};
    const std::string module = "src/render.ts";
    const std::string imports = "import './a';\nimport './b';\nimport './c';\n";
    const auto source = imports + "export function processImageTiles() {\n" + code.substr(lead.size());
    capped.write(module, source);
    std::map<std::string, std::string> modules{{module, fnv1a64(source)}};
    for (auto file : {"src/a.ts", "src/b.ts", "src/c.ts"}) {
        const std::string content = "export const ready = true;\n";
        capped.write(file, content);
        modules.emplace(file, fnv1a64(content));
    }
    capped.publish();
    auto config = capped.options;
    config.generated_snapshot = GeneratedSnapshot::load(config);
    SourceTerminology names;
    names.build(db.get(), config, modules);
    plan.owner_index = &names;
    const auto reading = [&](std::string_view prefix, int lines) {
        const auto origin = Json{{"path", module}, {"range_origin", "bounded-text-fallback"},
            {"byte_start", 0}, {"byte_end", prefix.size()}, {"start_line", 1}, {"end_line", lines},
            {"source_content_hash", modules.at(module)}, {"span_hash", fnv1a64(prefix)}};
        return collect_source_context(config, config.generated_snapshot->id(), Json::array({origin}),
            modules, std::nullopt, question, SourceContextScope::with_relations, nullptr,
            QuestionIntent::implementation, &plan);
    };
    const auto limited = reading(imports, 3);
    expect(limited.at("relations").size() == 3 && limited.at("bodies").size() == 5 &&
           limited.at("bodies").back().at("range_origin") == "compound-name-window",
           "a compound name and a later decision must share the related body budget");
    const auto available = reading(std::string_view(imports).substr(0, imports.rfind("import")), 2);
    expect(available.at("relations").size() == 2 && available.at("bodies").size() == 5 &&
           available.at("bodies").back().at("text") == setup + branch,
           "the decision is eligible when one related slot remains after the compound name");
}

void guard_delivery_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".ts"};
    const std::string path = "src/queue.ts";
    const std::string dependency = "src/setup.ts";
    const std::string imported = "export const setup = 1;\n/*" + std::string(4600, 'x') + "*/\n";
    const std::string lead = "import './setup';\n";
    const std::string prefix = lead + "export function admit(total: number) {\n";
    const std::string check = "  if (total > max_parcels) return false;\n";
    const std::string code = prefix + check + "  return true;\n}\n";
    f.write(path, code);
    f.write(dependency, imported);
    f.publish();
    auto options = f.options;
    options.generated_snapshot = GeneratedSnapshot::load(f.options);
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open import guard tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const std::map<std::string, std::string> files{{path, fnv1a64(code)}, {dependency, fnv1a64(imported)}};
    SourceTerminology terms;
    if (options.generated_snapshot->manifest().contains("source_glossary"))
        terms.build(db.get(), options, files);
    const std::string question = "Where is the cap on queued parcels checked?";
    SourcePassageQuery words(db.get(), question, true, false);
    SourcePreference plan;
    plan.owner_index = &terms;
    plan.passages = &words;
    plan.guard = GuardHint{path, files.at(path), fnv1a64(check), prefix.size(), prefix.size() + check.size(), prefix.size()};
    const auto ranked = Json::array({Json{{"path", path}, {"range_origin", "bounded-text-fallback"},
        {"byte_start", 0}, {"byte_end", lead.size()}, {"start_line", 1}, {"end_line", 1},
        {"source_content_hash", files.at(path)}, {"span_hash", fnv1a64(lead)}}});
    const auto read = [&](SourceContextScope scope) {
        return collect_source_context(options, options.generated_snapshot->id(), ranked, files, std::nullopt,
            question, scope, nullptr, QuestionIntent::implementation, &plan);
    };
    const auto result = read(SourceContextScope::with_relations);
    expect(result.at("omissions").size() == 1 &&
           result.at("omissions").front().at("reason") == "related-file-too-large" &&
           result.at("omissions").front().at("path") == dependency && !result.at("collection_complete").get<bool>() &&
           result.at("bodies").size() == 2 && result.at("bodies").back().at("text") == check &&
           result.at("bodies").back().at("span_hash") == fnv1a64(check) &&
           !result.at("bodies").back().contains("target_symbol"),
           "an oversized import stays visible alongside a separately verified decision");
    plan.guard->span_hash = fnv1a64("different");
    rejected([&] { (void)read(SourceContextScope::with_relations); }, "source-context-binding");
    expect(read(SourceContextScope::selected).at("bodies").size() == 1,
           "a selected-only read cannot follow the old decision hint");
}

void question_role_checks() {
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open role tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    {
        SourceConcepts labels;
        labels.prepare({{"term", "term"}, {"page", "page"}, {"form", "form"}},
                       {{"page", {{"sheet", "sheet"}}}});
        SourceConcepts::Support support;
        labels.count("", support);
        labels.count("4erm", support); // same first-byte bit as term
        labels.count("term" + std::string(32, 'x'), support); // same length bucket
        expect(!support.groups && !support.exact, "stem filter collision became a concept");
        labels.count("sheet", support);
        expect(support.groups && !support.exact, "alias lost or promoted to a direct match");
        const auto group = support.groups;
        labels.count("page", support);
        expect(support.groups == group && support.exact == group, "alias duplicated its family");
        labels.count("term", support);
        expect(support.anchored(), "a direct term was filtered out");

        SourcePassageQuery names(db.get(), "read HTTP URLs", true, false);
        expect(names.word_bits("readHTTPURLs") == names.word_bits("read HTTPURLs") &&
               names.word_bits("readURLs") == names.word_bits("read URLs") &&
               names.word_bits("readURLs") != names.word_bits("read"),
               "acronym plurals changed during identifier splitting");
        SourcePassageQuery passage(db.get(), "archive parcel", true, false);
        expect(passage.match("void archiveParcel() { }").strength &&
               passage.match("void parcelArchive() { }").strength &&
               !passage.match("void archiveUnknownParcel() { }").strength,
               "streamed tokens changed identifier adjacency");
        SourcePassageQuery scoring(db.get(), "archive parcel shipment", true, false);
        expect(scoring.concepts().active(), "scoring fixture requires three independent concepts");
        SourceConcepts::Ranking weights;
        weights.weights.fill(100);
        const std::string declaration = "// transfer\nvoid archiveParcel() { }";
        const auto named = scoring.support(declaration, "src/job.cpp", weights, nullptr, true);
        const auto optional = scoring.support(declaration, "src/job.cpp", weights, nullptr, false);
        expect(named.score > 0 && named.score == optional.score && named.header == 12 && optional.header == named.header,
               "deferring name evaluation changed the score or the original header offset");
        expect(!scoring.support("// archiveParcel() { }", "archiveParcel.cpp", weights, nullptr, false).score &&
               !scoring.support("archive(parcel);", "src/job.cpp", weights, nullptr, true).score &&
               scoring.support("archive(parcel);", "src/job.cpp", weights, nullptr, false).score,
               "required names and independently supported statements have different eligibility");
        SourcePassageQuery diagnostic(db.get(), "parcel weight mismatch", true, false);
        const std::string message = "parcel weight mismatch";
        const auto log = [&](std::size_t bytes) {
            return diagnostic.match("weight(); /* skip */ log(\"" + message +
                                    std::string(bytes - message.size(), ' ') + "\");");
        };
        expect(log(192).strength == 1 && !log(193).strength &&
               !diagnostic.match("weight(); // \"parcel weight mismatch\"").strength &&
               !diagnostic.match("weight(); /* \"parcel weight mismatch\" */").strength &&
               !diagnostic.match("log(\"parcel weight mismatch\");").strength,
               "only a bounded diagnostic with independent code evidence can support a passage");
    }
    const auto score = [&](std::string_view question, std::string_view text) {
        return SourcePassageQuery(db.get(), question, true, false).statement_score(text, "src/unit.cpp");
    };
    const auto predicate = [&](std::string_view question, std::string_view text) {
        return SourcePassageQuery(db.get(), question, true, false).predicate_score(text, "src/unit.cpp");
    };
    const auto accepts = [&](std::string_view question, std::string_view text) {
        return predicate(question, text).strength != SourcePassageQuery::Predicate{}.strength;
    };
    constexpr auto guard = "Where does the carrier check parcel weight before pickup?";
    expect(accepts(guard, "if (parcel.weight != expected) return;") &&
           accepts(guard, "if (weight != expected)\n    throw Error(\"parcel rejected\");") &&
           !accepts(guard, "if (weight != expected)\n    record();\n    throw Error(\"parcel rejected\");") &&
           !accepts(guard, "if (n != 1)\n    throw Error(\"parcel weight\");") &&
           !accepts(guard, "/* if (parcel.weight != expected) */") &&
           !accepts(guard, "if (parcel.weight != expected)\n*/") &&
           !accepts(guard, "// if (parcel.weight != expected)\n") &&
           !accepts(guard, "log(\"parcel.weight != expected\");") &&
           !accepts(guard, "if (n != 1) return; log(parcel.weight);"),
           "predicate needs actual operands and an immediately related action");
    constexpr auto fields = "How does shipping validate destination regions?";
    expect(accepts(fields, "const auto& regions = data.at(\"destination\");\nif (regions != value) return;") &&
           !accepts(fields, "const auto& other = data.at(\"destination\");\nif (regions != value) return;") &&
           accepts(fields, "if (data.at(\"destination\") != region) return;") &&
           !accepts(fields, "if (n != region) return; // data.at(\"destination\")") &&
           !accepts(fields, "if (n != region) return; /* data.at(\"destination\") */"),
           "a literal field can explain its own predicate, without promoting prose");
    expect(accepts("Where is the number of tickets capped?", "if (tickets.size() >= 42) reject();") &&
           !accepts("Where do we reject orders greater than the credit limit?", "if (order < creditLimit) reject();") &&
           !accepts("Which tests check the parcel weight?", "if (parcel.weight != target) reject();") &&
           !accepts("Where do we check the parcel weight?", "if (tickets.size() >= 42) reject();"),
           "limits, comparison direction and explicit tests keep separate intent");
    for (const auto* question : {"Where do we increment the total for delivered parcels?",
                                 "How are delivered parcels counted?",
                                 "Where is the number of delivered parcels increased?"}) {
        const auto hit = score(question, "++delivered_parcels;");
        expect(hit && hit > score(question, "total += parcels.size();"),
               "a measure word cannot replace the object being counted");
    }
    constexpr auto empty = "How does a parcel dispatch handle an empty shipment?";
    const auto absence = SourcePassageQuery(db.get(), empty, true, false);
    expect(score(empty, "if (dispatch_shipment.size() == 0) skip();") &&
           score(empty, "if (dispatch_shipment.empty()) skip();") &&
           absence.statement_score("if (n == 0) skip();", "src/dispatch.cpp",
                                   "const int n = shipment.size();\n") &&
           !score(empty, "if (!dispatch_shipment.empty()) skip();") &&
           !score(empty, "if (dispatch_shipment.size() == 0 + fee) skip();") &&
           !score(empty, "dispatch_shipment.size = 0;") &&
           !score(empty, "// if (dispatch_shipment.size() == 0) skip();") &&
           !score("How do we handle a non-empty shipment in dispatch?", "if (dispatch_shipment.empty()) skip();") &&
           !absence.statement_score("if (n == 0) skip();", "src/dispatch.cpp",
                                    "const int n = shipment.size();\nchange(n);\n"),
           "empty guards require executable evidence for the operand, including across a contiguous boundary");
    constexpr auto bound = "Where does the dispatch quota constrain the parcel batch size?";
    expect(score(bound, "dispatch.parcel_batch_size = quota;") &&
           !score(bound, "dispatch.parcel_batch_size = make_quota();") &&
           !score(bound, "dispatch.parcel_batch_size = parcel_size;") &&
           !score(bound, "dispatch.parcel_batch_size == quota;"),
           "a bound must supply the assigned value");
    expect(score("Where does the parcel cursor advance?", "parcel_cursor++;") &&
           !score("Where does the parcel cursor advance?", "send(parcel_cursor, i++);"),
           "unrelated increments within an argument list do not advance the requested object");
    constexpr auto release = "Where are pending parcels cleared before incrementing a dispatch counter?";
    expect(score(release, "pending_parcels.clear();") && !score(release, "++dispatch_counter;") &&
           !score("How do we restore a dispatch counter after clearing pending parcels?", "pending_parcels.clear();") &&
           !score("Where are pending parcels cleared and the dispatch counter increased?", "pending_parcels.clear();"),
           "a secondary action or an ambiguous conjunction stole the main predicate");
    constexpr auto reset = "Where is the pending delivery flag reset?";
    expect(score(reset, "pending_delivery = false;") && score(reset, "pending_delivery = 0;") &&
           !score(reset, "if (pending_delivery == 0) wait();") && !score(reset, "pending_delivery != 0;") &&
           !score(reset, "pending_delivery += 0;") && !score(reset, "pending_delivery = 0 + active;"),
           "a comparison or arithmetic expression is not a direct reset");
    constexpr auto erase = "Where do we remove the reserved seat?";
    expect(score(erase, "const auto slot = reservedSeat();\nitems.erase(slot);") &&
           !score(erase, "const auto slot = reservedSeat();\nitems.erase(other);") &&
           !score(erase, "const auto slot = reservedSeat();\nitems.erase(other.slot);") &&
           !score(erase, "const auto slot = reservedSeat();\nitems.erase(slot());") &&
           !score(erase, "const auto slot = reservedSeat();\nslot = changed();\nitems.erase(slot);") &&
           !score(erase, "{ const auto slot = reservedSeat(); }\nitems.erase(slot);") &&
           !score(erase, "// const auto slot = reservedSeat();\nitems.erase(slot);"),
           "local operand evidence requires an adjacent initializer and the same bare name");
    constexpr auto condition = "Where is the pickup list disposed when no riders remain?";
    expect(score(condition, "if (!riders.empty()) {\n    pickupList.dispose();") <
           score(condition, "if (riders.empty()) {\n    pickupList.dispose();"),
           "negative and positive emptiness checks have opposite meanings");
    expect(source_question_intent({"how", "does", "dispatch", "enforce", "a", "callback", "budget"}) ==
               QuestionIntent::implementation &&
           source_question_intent({"where", "is", "budget", "passed", "as", "a", "callback"}) ==
               QuestionIntent::callback,
           "a singular callback can qualify a budget without asking for callback sites");
}

void complementary_field_checks(const fs::path& parent) {
    Fixture f(parent);
    const std::string head = "void Shipment::report() {\n    auto row = Json{{\"parcel_inspected\", true}};\n";
    const std::string gap = "    // " + std::string(1180, 'x') + "\n";
    const std::string write = "    row[\"damaged_boxes\"] = damaged;\n";
    const std::map<std::string, std::string> files{
        {"src/report.cpp", head + gap + write + "}\n"},
        {"src/neighbor.cpp", head + "}\nvoid Shipment::other() {\n" + write + "}\n"},
        {"src/duplicate.cpp", head + gap + write + write + "}\n"},
        {"src/comment.cpp", head + "    /*\n" + write + "    */\n}\n"},
        {"src/comparison.cpp", head + "    if (row[\"damaged_boxes\"] == damaged) return;\n}\n"},
        {"src/nested.cpp", head + "    auto build = [&]() {\n" + write + "    };\n}\n"},
        {"src/prose.cpp", "void Shipment::report() {\n    // {\"parcel_inspected\", true}\n" + gap + write + "}\n"}
    };
    std::map<std::string, std::string> sources;
    for (const auto& [path, text] : files) {
        f.write(path, text);
        sources.emplace(path, fnv1a64(text));
    }
    f.publish();
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open complementary field tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    SourceTerminology terms;
    terms.build(db.get(), f.options, sources);
    const auto pick = [&](const std::string& path, std::string_view question, DecisionBudget budget = {},
                          bool visible = false, bool edited = false) {
        auto text = files.at(path);
        if (edited) text[text.find(" = damaged") + 3] = 'D';
        const auto end = visible ? text.size() : text.find('\n', text.find('\n') + 1) + 1;
        Json bodies = Json::array({Json{{"path", path}, {"role", "selected"},
            {"byte_start", 0}, {"byte_end", end}, {"start_line", 1},
            {"end_line", std::count(text.begin(), text.begin() + end, '\n')},
            {"source_content_hash", sources.at(path)}, {"text", text.substr(0, end)}}});
        SourcePassageQuery words(db.get(), question, true, false);
        SourcePreference plan{SourceFocus::lexical, {}};
        plan.passages = &words;
        plan.owner_index = &terms;
        const DecisionSource source{path, text};
        return complementary_field_write(f.options, plan, bodies, std::span(&source, 1), budget);
    };
    constexpr auto question = "Where is parcel inspection recorded and how are damaged boxes reported?";
    for (const auto* description : {question, "Where does Shipment::report set parcel_inspected and damaged_boxes?",
             "How does report show whether a parcel was inspected and count the damaged boxes?"}) {
        const auto result = pick("src/report.cpp", description);
        expect(result && result->at("start_line") == 4 && result->at("end_line") == 4 &&
               result->at("byte_start") == head.size() + gap.size() &&
               result->at("byte_end") == head.size() + gap.size() + write.size() &&
               result->at("span_hash").get<std::string>() == fnv1a64(write),
               "second requested field must fit whole and keep its verified coordinates");
    }
    for (const auto& [path, text] : files)
        if (path != "src/report.cpp") expect(!pick(path, question), ("invalid field supplement in " + path).c_str());
    expect(!pick("src/report.cpp", question, {}, true) &&
           !pick("src/report.cpp", "Where is parcel inspection recorded and what is the destination?") &&
           !pick("src/report.cpp", question, {0, 65536, 8}) &&
           !pick("src/report.cpp", question, {64, 512, 8}) &&
           !pick("src/report.cpp", question, {64, 65536, 0}), "field supplement ignored selection or budget");
    rejected([&] { pick("src/report.cpp", question, {}, false, true); }, "source-read-span-mismatch");
}

void compound_field_window_checks() {
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open field tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const std::string query = "How does the warehouse report track damaged parcels and notify the carrier?";
    SourcePassageQuery words(db.get(), query, true, false);
    expect(words.multi_operation(query), "exercise the multi-operation window");
    const std::string prefix = "auto result = carrier(warehouse);\n" + std::string(24, '\n');
    const std::string write = "    if (damaged) row[\"damaged_parcels\"] = damaged;\n";
    const auto retains_selection = [&](const std::string& statement, bool selected = true) {
        const std::string code = prefix + "void Warehouse::build() {\n" + statement + "}\n";
        Json original{{"byte_start", prefix.size()}, {"byte_end", selected ? code.size() : prefix.size() + 4}};
        const auto hit = OperationWindows{&words}.find("src/warehouse_report.cpp", code, &original);
        expect(hit.primary.has_value(), "a visible field or competing call must be delivered");
        const auto& span = *hit.primary;
        const auto begin = span.at("byte_start").get<std::size_t>();
        const auto end = span.at("byte_end").get<std::size_t>();
        const auto text = std::string_view(code).substr(begin, end - begin);
        expect(begin < end && end <= code.size() && text.size() <= 720 &&
               fnv1a64(text) == span.at("span_hash").get_ref<const std::string&>() &&
               span.at("range_origin") == "operation-window", "field window remains byte bound");
        return begin >= prefix.size() && text.find("row[") != text.npos;
    };
    expect(retains_selection(write) && retains_selection("    row['damagedParcels'] = damaged;\n") &&
           retains_selection(std::string(660, ' ') + "prepare();\n" + write),
           "the verified field write should survive a matching call in another function");
    expect(!retains_selection("    // " + write) && !retains_selection("    /*\n" + write + "    */\n") &&
           !retains_selection("    log(\"row['damaged_parcels'] = damaged\");\n") &&
           !retains_selection("    if (row[\"damaged_parcels\"] == damaged) return;\n") &&
           !retains_selection("    row[\"damaged_parcels\"] = unrelated;\n") &&
           !retains_selection("    row[\"parcel_code\"] = parcel;\n") &&
           !retains_selection(write, false),
           "prose, reads, weak matches and writes outside the selected bytes must not block refinement");
    const auto combined = prefix + write;
    const Json both{{"byte_start", 0}, {"byte_end", combined.size()}};
    expect(!OperationWindows{&words}.find("src/warehouse_report.cpp", combined, &both).primary,
           "narrowing the field window would lose a separately requested call");
}

void operation_statement_checks(const fs::path& parent) {
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open statement tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const auto score = [&](std::string_view question, std::string_view text) {
        return SourcePassageQuery(db.get(), question, true, false).statement_score(text, "src/unit.cpp");
    };
    constexpr auto count = "Where does the warehouse increment its packed parcel counter?";
    expect(score(count, "++packed_parcels;\n") && score(count, "packedParcels += size;\n") &&
           !score(count, "--packed_parcels;") && !score(count, "for (; packedParcels < capacity; ++i) {}") &&
           !score(count, "send(packedParcels); ++i;") && !score(count, "log(\"++packed_parcels;\");") &&
           !score(count, "// ++packed_parcels;\n") && !score(count, "/*\n++packed_parcels;\n") &&
           !score(count, "++packed_parcels;\n*/") &&
           !score("Which tests increment the packed parcel counter?", "++packed_parcels;"),
           "a counter needs a matching operand in code, with the requested direction");
    expect(score("How are failed deliveries decremented?", "failed_deliveries--;") &&
           score("How are unused addresses removed?", "addresses.erase(unused);") &&
           score("Where are the input buffers swapped?", "std::swap(input, buffers);") &&
           !score("Where do we remove and increment failed deliveries?", "++failed_deliveries;"),
           "independent operations should not supply evidence for each other");
    constexpr auto compare = "Where do we reject orders greater than the credit limit?";
    expect(score(compare, "if (order > creditLimit) return;") &&
           !score(compare, "if (order < creditLimit) return;") &&
           !score(compare, "auto v = parse<creditLimit>(order);") &&
           !score(compare, "log(\"order > creditLimit\");"),
           "a comparison needs the right direction and actual operands");
    constexpr auto mask = "How do we blank selected columns of a record?";
    expect(score(mask, "for (auto column : selected) record[column] = ' ';") &&
           !score(mask, "record[selectedColumn] = '*';") &&
           !score(mask, "/* record[selectedColumn] = ' '; */"),
           "only a space written by executable code supports a blanking request");
    expect(score("Where does the ledger reject duplicate parcel keys?",
                 "if (!ledger.insert(parcelKey).second) fail();") &&
           !score("Where does the ledger reject duplicate parcel keys?", "ledger.insert(parcelKey);"),
           "an unchecked insertion alone is not a duplicate guard");
    expect(source_question_intent({"where", "does", "work", "stop", "after", "too", "many", "callbacks"}) ==
               QuestionIntent::implementation &&
           source_question_intent({"where", "are", "callbacks", "passed", "to", "the", "limit", "handler"}) ==
               QuestionIntent::callback &&
           source_question_intent({"where", "is", "limit", "passed", "as", "a", "callback"}) ==
               QuestionIntent::callback,
           "counted events and function-value queries take different routes");

    Fixture f(parent);
    // Strong name hits can fill the shortlist without performing the update.
    for (int i = 0; i < 12; ++i)
        f.write("src/note" + std::to_string(i) + ".cpp",
                "int warehouse_increment_packed_parcel_counter() { return 0; }\n");
    const std::string code = "void finish() {\n    ++packed_parcels;\n}\n";
    f.write("src/shelf.cpp", code);
    const auto read = [&] {
        f.publish();
        SourceDiscoveryIndex reader(f.options);
        return reader.context(f.options, count).at("results")[0].at("candidates");
    };
    const auto selected = read();
    expect(selected.size() == 8 && selected.front().at("path") != "src/shelf.cpp" &&
           selected[1].at("path") == "src/shelf.cpp" && selected[1].at("range_origin") == "implementation-detail",
           "a statement can supplement the lexical lead inside a full shortlist");
    f.write("src/other.cpp", code);
    const auto tied = read();
    expect(std::none_of(tied.begin(), tied.end(), [](const Json& row) {
        return row.at("range_origin") == "implementation-detail";
    }), "equally supported statements in different files cannot nominate one file");
}

void statement_search_checks(const fs::path& parent) {
    const auto question = "Where does the code select delivery lanes?";
    for (const auto& statement : {"if select_delivery_lanes(batch):", "for lane in select_delivery_lanes(batch):",
                                  "async with select_delivery_lanes(batch):",
                                  "async for lane in select_delivery_lanes(batch):"}) {
        Fixture f(parent);
        f.options.profile.source_fact_extensions.push_back(".py");
        f.write("src/dispatch.py", std::string("async def dispatch(batch):\n    ") + statement +
                                   "\n        return batch\n");
        f.publish();
        SourceDiscoveryIndex reader(f.options);
        const auto answer = reader.context(f.options, question);
        const auto& candidates = answer.at("results")[0].at("candidates");
        expect(!candidates.empty() && candidates.front().at("path") == "src/dispatch.py" &&
               candidates.front().at("range_origin") != "implementation-window" &&
               candidates.front().at("range_origin") != "referenced-definition" &&
               answer.at("context").at("bodies").front().at("text").get_ref<const std::string&>().find(statement) !=
                   std::string::npos,
               "a control statement keeps its code evidence but is not aligned as a definition");
    }
}

void adjacent_declaration_checks(const fs::path& parent) {
    for (const bool script : {false, true}) {
        Fixture f(parent);
        f.options.profile.source_fact_extensions.push_back(".ts");
        const std::string description = script ? "Is the item ready for a midnight sailing?" :
                                                  "Reports the cost of an overnight shipment.";
        const std::string method = script ? "export function readyToLeave() { return true; }\n\n" :
                                            "int parcel_fee() { return dollars; }\n\n";
        const std::string following = script ?
            "export function midnightSailingReady(item) {\n    return !!item;\n}\n" :
            "int overnightShipmentCost() {\n    auto sum = 0;\n    return sum + 1;\n}\n\n";
        const auto boundary = method + "// " + std::string(20, 'z') + "\n";
        const auto source = "// " + std::string(16, 'p') + "\n// " + description + "\n" +
                            boundary + following + "// " + std::string(839, 'e') + "\n";
        f.write(script ? "src/pier.ts" : "src/pier.cpp", source);
        f.publish();
        SourceDiscoveryIndex index(f.options);
        const auto answer = index.context(f.options, script ?
            "Which code asks if the item is ready for a midnight sailing?" :
            "Which method has this responsibility? Reports the cost of an overnight shipment.");
        const auto& candidates = answer.at("results")[0].at("candidates");
        expect(candidates.size() == 2 && candidates[0].at("start_line") == 6 &&
               candidates[0].at("range_origin") == "implementation-window" &&
               candidates[1].at("range_origin") == "referenced-definition" &&
               candidates[1].at("byte_end") == candidates[0].at("byte_start") &&
               candidates[1].at("span_hash") == fnv1a64(boundary) &&
               answer.at("context").at("bodies")[1].at("text") == boundary,
               "an adjacent declaration ends on a whole line before the already selected implementation");
    }
}

void implementation_evidence_checks(const fs::path& parent) {
    const std::string branch = "    if not rows:\r\n        return None\r\n"
                               "    if len(rows) >= limit:\r\n        return 24\r\n    return 12\r\n";
    const std::string path = "src/shipping.py";
    const auto question = "When does the code assign cold parcels to delivery lanes by market?";
    for (bool dense : {false, true}) {
        Fixture f(parent);
        f.options.profile.source_fact_extensions.push_back(".py");
        std::string source;
        for (int i = 0; i < 94; ++i)
            source += "def lug" + std::to_string(i) + "():\n    return " + std::to_string(i) + "\n\n";
        for (int i = 0; i < 90; ++i) source += dense ? "\n" : "# " + std::string(72, 'q') + "\n";
        source += "def go(rows, limit):\r\n    \"\"\"Assign cold parcels to delivery lanes by market.\r\n    " +
                  std::string(1330, 'k') + "\r\n    \"\"\"\r\n" + branch + "\r\ndef next_day():\r\n    return 0\r\n";
        f.write(path, source);
        for (int i = 0; i < 10; ++i)
            f.write("src/other" + std::to_string(i) + ".py", "# Alternative parcel record and market summaries\n");
        f.publish();
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(f.options);
        const auto full = probe_generated_path(binding, path, 64);
        expect(!full.complete, "the complete file must exceed the path probe budget");
        const auto glossary = read_file(binding.out_root / kSourceGlossaryFile);
        expect(glossary.find("\t373\t373\t381\t") != glossary.npos &&
               glossary.find("\tgo\n") != glossary.npos && glossary.find("\tgo\t") == glossary.npos,
               "a short callable has an exact location without adding a searchable name");
        Json saved;
        for (int pass = 0; pass < 2; ++pass) {
            SourceDiscoveryIndex reader(binding, f.base / "cache");
            const auto result = reader.context_at_snapshot(binding, question);
            const auto& bodies = result.at("context").at("bodies");
            if (pass) expect(bodies == saved, "restored reader returns identical completion evidence");
            saved = bodies;
            const auto extra = std::find_if(bodies.begin(), bodies.end(), [](const auto& row) {
                return row.at("range_origin") == "implementation-detail";
            });
            expect(!bodies.empty() && bodies.front().at("path") == path && (extra == bodies.end()) == dense,
                   "an incomplete local interval retains the leading evidence and infers no continuation");
            if (!dense) {
                expect(extra->at("role") == "related" && extra->at("target_symbol") == "go" &&
                       extra->at("start_line") == 377 && extra->at("end_line") == 381 &&
                       extra->at("text") == branch && extra->at("span_hash") == fnv1a64(branch) &&
                       extra->at("byte_start") == source.find(branch) &&
                       extra->at("byte_end") == source.find(branch) + branch.size(),
                       "the second early branch is visible with its exact CRLF bytes and no adjacent method");
            }
            const auto partial = reader.selected_context_at_snapshot(binding, question);
            const auto& selected = partial.at("context").at("bodies");
            expect(std::none_of(selected.begin(), selected.end(), [](const auto& row) {
                return row.at("role") == "related" || row.at("range_origin") == "implementation-detail";
            }), "selected-only reads do not consult interval hints");
        }
    }
}

void description_selection_checks(const fs::path& parent) {
    for (const bool tie : {false, true}) {
        Fixture f(parent);
        f.options.profile.source_fact_extensions.push_back(".py");
        const std::string title = "def arrange_cartons(rows):\n";
        const std::string opening = "    if not rows:\n        return []\n    return arrange(rows)\n";
        const auto code = "# " + std::string(960, 'k') + "\n" + title +
            "    \"\"\"Distribute fragile parcels into numbered bins.\n    " +
            std::string(1400, 'x') + "\n    \"\"\"\n" + opening + "\ndef pass_other(rows):\n    return 0\n";
        f.write("src/store.py", code);
        std::string distractor;
        for (int i = 0; i < 5; ++i)
            distractor += std::string(tie ? "# " : "// ") + "fragile parcels distribute numbered bins\n";
        f.write(tie ? "src/ramp.py" : "src/ramp.cpp", distractor);
        for (int n = 0; n < 10; ++n)
            f.write("src/gate" + std::to_string(n) + ".py", "# numbered parcels and crates\n");
        f.publish();
        const std::string question = "Where do we distribute fragile parcels into numbered bins?";
        auto options = f.options;
        options.generated_snapshot = GeneratedSnapshot::load(f.options);
        SourceDiscoveryIndex reader(options);
        const auto result = reader.context_at_snapshot(options, question);
        const auto& bodies = result.at("context").at("bodies");
        expect(bodies.at(1).at("path") == "src/store.py" && bodies.at(1).at("start_line") == 3,
               "the description, without its header, is the second selected excerpt");
        std::vector<std::string> parts;
        for (const auto& row : bodies) {
            if (row.at("role") != "related" || row.at("range_origin") != "implementation-detail") continue;
            const auto text = row.at("text").get<std::string>();
            expect(row.at("path") == "src/store.py" && row.at("target_symbol") == "arrange_cartons" &&
                   row.at("span_hash") == fnv1a64(text) && row.at("byte_start") == code.find(text) &&
                   row.at("byte_end") == code.find(text) + text.size(), "independent ranges keep exact bindings");
            parts.push_back(text);
        }
        expect(tie ? parts.empty() : parts == std::vector<std::string>{title, opening},
               "only a unique description permits a second file to supply the header and first statements");
        const auto selected = reader.selected_context_at_snapshot(options, question);
        for (const auto& item : selected.at("context").at("bodies"))
            expect(item.at("role") == "selected", "an additional description never expands selected-only reads");
    }
}

void glossary_location_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions.push_back(".py");
    f.write("src/parcel.py", "def route_item(item):\n    return item\n");
    auto generated = generate_outputs(f.options.profile, f.options.root);
    auto& terms = generated.files.at(std::string(kSourceGlossaryFile));
    auto& manifest = generated.files.at((kGeneratedDir / "manifest.json").generic_string());
    const auto publish = [&](const std::string& text) {
        // Rebind the fixture so that the row parser, not the outer checksum,
        // is what rejects an inconsistent location.
        auto root = Json::parse(manifest);
        terms = text;
        for (auto& entry : root.at("generated_file_integrity").at("files")) {
            if (entry.at("path").get_ref<const std::string&>() != kSourceGlossaryFile) continue;
            entry["bytes"] = terms.size();
            entry["content_hash"] = fnv1a64(terms);
        }
        for (auto& output : root.at("outputs"))
            if (output.at("path").get_ref<const std::string&>() == kSourceGlossaryFile)
                output["rows"] = std::count(terms.begin(), terms.end(), '\n');
        manifest = root.dump() + "\n";
        shin::generated_io::IndexLock lock(f.options.out_root, shin::generated_io::LockMode::exclusive,
                                           shin::generated_io::LockTarget::writer);
        shin::generated_io::publish_snapshot(f.options.out_root, kGeneratedDir, generated.files);
    };
    const std::string first = "@0\t1\t1\t2\t0000000000000000\troute_item\n";
    const std::string second = "@0\t2\t2\t2\t0000000000000000\tother\n";
    const std::string native = "~0\t0\t4\t8\t10\t20\tfnv1a64:0000000000000000\n";
    for (const auto& text : {second + first, first + "0\t1\t0\t0\t\tother\t\n",
                             native + first, native + native, "~1" + native.substr(2),
                             "~0\t0\t4\t8\t3\t20\tfnv1a64:0000000000000000\n" + native,
                             first + "~0\t0\t4\t8\t10\t20\tmissing\n",
                             "@1" + first.substr(2), "@0\t0" + first.substr(4),
                             first.substr(0, first.size() - 1), first + "@0\t1\t1\t2\twrong\titem\n"}) {
        publish(text);
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(f.options);
        rejected([&] { SourceDiscoveryIndex reader(binding); }, "index-corrupt");
    }

    GeneratedRows rows;
    auto& file = rows.source_facts.sources.emplace_back();
    rows.source_facts.scanned_file_count = 1;
    file.path = "src/queue.py";
    file.status = "scanned";
    FactRow fact;
    fact.path = file.path;
    fact.record_type = "python-function";
    fact.status = "active";
    fact.verification_level = "source-observed";
    fact.range_origin = "syntax";
    fact.source = "source-fact:fixture";
    fact.symbol_name = "ship_item";
    fact.span_hash = fnv1a64("fixture");
    rows.facts.reserve(kGlossaryNames / 2 + 1);
    for (int i = 1; rows.facts.size() <= kGlossaryNames / 2; ++i) {
        fact.line = fact.start_line = fact.end_line = i;
        rows.facts.push_back(fact);
    }
    const auto dictionary = source_glossary(rows);
    expect(dictionary.find('@') == dictionary.npos &&
           static_cast<std::size_t>(std::count(dictionary.begin(), dictionary.end(), '\n')) == rows.facts.size(),
           "location overflow drops the entire optional section and keeps the complete vocabulary");
    rows.facts.pop_back();
    const auto full = source_glossary(rows);
    expect(static_cast<std::size_t>(std::count(full.begin(), full.end(), '\n')) == kGlossaryNames &&
           full.find('@') != full.npos, "the exact record limit admits all locations");
    file.native_bodies.push_back({0, 4, 8, 10, 20, fnv1a64("fixture")});
    expect(source_glossary(rows) == full, "optional body rows must not displace vocabulary or syntax ranges");
}

void short_description_checks(const fs::path& parent) {
    const auto linked = [](const Json& result) {
        const auto& candidates = result.at("results").at(0).at("candidates");
        return std::count_if(candidates.begin(), candidates.end(), [](const Json& row) {
            return row.at("range_origin") == "referenced-definition";
        });
    };
    for (const bool ambiguous : {false, true}) {
        Fixture f(parent);
        f.options.profile.source_fact_extensions.push_back(".py");
        const std::string declaration = "def duplicate_manifest(payload: dict) -> dict:\n    return dict(payload)\n";
        f.write("src/consignment.py", declaration);
        if (ambiguous) f.write("src/gate.py", "def clone_manifest(payload):\n    return payload.copy()\n");
        for (int n = 0; n < 11; ++n)
            f.write("src/panel" + std::to_string(n) + ".py", "# Copy the manifest. Copy this manifest. Copy manifest.\n");
        f.publish();
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(f.options);
        for (int pass = 0; pass < 2; ++pass) {
            SourceDiscoveryIndex reader(binding, f.base / "cache");
            for (const auto* question : {"Where does the code copy the manifest?", "How do we copy manifest?",
                                         "Where do we copy a manifest?", "How do we copy the manifest?"}) {
                const auto response = reader.context_at_snapshot(binding, question);
                expect(linked(response) == (ambiguous ? 0 : 1), "a unique short description requires one ordered name");
                if (ambiguous) continue;
                const auto& parts = response.at("context").at("bodies");
                expect(std::any_of(parts.begin(), parts.end(), [&](const Json& body) {
                    return body.at("path") == "src/consignment.py" && body.at("text") == declaration &&
                           body.at("role") == "selected" && body.at("span_hash") == fnv1a64(declaration);
                }), "the masked declaration, not the distractor, supplies the source evidence");
                expect(linked(reader.selected_context_at_snapshot(binding, question)) == 0,
                       "transitional reads cannot use terminology from an earlier publication");
            }
            for (const auto* question : {"Where is the manifest copy?", "Where do we copy a transaction?",
                                         "How do we not copy a manifest?", "Who calls duplicate_manifest?"})
                expect(linked(reader.context_at_snapshot(binding, question)) == 0,
                       "a different object, order, exclusion or explicit graph request cannot use the short phrase");
        }
    }
}

void association_checks(const fs::path& parent) {
    expect(source_question_intent({"why", "is", "input", "rejected"}) == QuestionIntent::implementation &&
           source_question_intent({"why", "is", "input", "never", "rejected"}) == QuestionIntent::literal,
           "causal questions still honor negation");
    expect(source_question_intent({"when", "does", "delivery", "retry"}) == QuestionIntent::condition &&
           source_question_intent({"please", "when", "is", "stock", "reserved"}) == QuestionIntent::condition &&
           source_question_intent({"when", "does", "delivery", "not", "retry"}) == QuestionIntent::literal &&
           source_question_intent({"when", "are", "callbacks", "registered"}) == QuestionIntent::callback &&
           source_question_intent({"when", "is", "dispatch", "defined"}) == QuestionIntent::definition &&
           source_question_intent({"when", "condition", "stock", "reserved"}) == QuestionIntent::lookup &&
           source_question_intent({"when", "is", "ready"}) == QuestionIntent::lookup,
           "conditional questions retain exclusions, explicit roles and keyword lookups");
    Fixture f(parent);
    for (int i = 0; i < 12; ++i)
        f.write("src/help" + std::to_string(i) + ".cpp",
                "const char* title = \"guard rejects too many questions for a tenant or marmots in a habitat\";\n"
                "const char* info = \"guard rejects too many workers for a department\";\n"
                "const char* hint = \"cancel a worker while running payroll\";\n"
                "const char* docs = \"which guard checks the limit for each device expiry\";\n"
                "const char* label = \"how does the library count the tickets sold at noon\";\n");
    const auto check = [](std::string name) {
        return "void inspect() {\n    if (" + name + ".size() > max) fail(\"" + name + "-limit\");\n}\n";
    };
    f.write("src/inbox.cpp", check("query"));
    f.write("src/warren.cpp", check("marmot"));
    f.write("src/first.cpp", check("thread"));
    f.write("src/second.cpp", check("thread"));
    f.write("src/labels.cpp", "void label() { print(\"query-limit\"); print(\"query-limit\"); }\n");
    f.write("src/old.cpp", "// if (query.size() > max) fail(\"query-limit\");\nvoid stale() {}\n");
    f.write("src/tests/limits.cpp", check("query"));
    f.write("src/plain.rsx", check("query"));
    f.write("src/used.cpp", "int package_sum() {\n    return sum;\n}\n");
    f.write("src/unused.cpp", "int package_total() {\n    return total;\n}\n");
    f.write("src/payment.cpp", "void charge() {\n    auto sum = package_sum();\n    send(sum);\n}\n");
    const std::string policy =
        "void admit() {\n"
        "    require(ttl < max, \"ttl-limit\");\n"
        "    require(ttl > min,\n"
        "            \"ttl-limit\");\n"
        "}\n";
    f.write("src/clock.cpp", "void setup() {}\n" + policy + "void other() {}\n");
    f.write("src/messages.cpp", "void fail() {\n    require(ttl < max, \"ttl-limit\");\n"
                               "    print(\"ttl-limit\");\n}\n");
    const std::string release =
        "void finish() {\n"
        "    auto thread = current();\n"
        "    // Cancel the worker.\n"
        "    abort_thread(thread);\n"
        "}\n";
    f.write("src/end.cpp", "void setup() {}\n" + release + "void other() {}\n");
    f.write("src/unrelated.cpp", "void setup() {\n    // Cancel the worker.\n}\n"
                                "void print() {\n    auto thread = current();\n    abort_thread(thread);\n}\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    Json initial;
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        const auto selected = [&](const char* q) {
            const auto context = reader.context_at_snapshot(binding, q).at("context");
            Json rows = Json::array();
            for (const auto& row : context.at("bodies"))
                if (row.at("role") == "selected") rows.push_back(row);
            return rows;
        };
        const auto questions = selected("Which guard rejects too many questions for a tenant?");
        if (!pass) initial = questions;
        else expect(initial == questions, "association ranking is stable after cache restore");
        expect(questions.size() == 8 && questions.at(3).at("path") == "src/inbox.cpp" &&
               questions.at(3).at("text") == check("query"),
               "query and limit corroborate a guard without literal terms");
        const auto tickets = selected("How does the library count the tickets sold at noon?");
        expect(tickets.at(3).at("path") == "src/used.cpp",
               "a name used in a separate matching fragment can distinguish otherwise similar declarations");
        const auto devices = selected("Which guard checks the limit for each device expiry?");
        expect(devices.at(3).at("path") == "src/clock.cpp" && devices.at(3).at("text") == policy &&
               devices.at(3).at("span_hash") == fnv1a64(policy),
               "two checks with one diagnostic outweigh a repeated string");
        const auto payroll = selected("How can we cancel a worker while running payroll?");
        const auto& block = payroll.at(3);
        expect(block.at("path") == "src/end.cpp" && block.at("range_origin") == "implementation-detail" &&
               block.at("text") == release && block.at("span_hash") == fnv1a64(release) &&
               block.at("start_line") == 2 && block.at("end_line") == 6,
               "an explanation must travel with the block containing its implementation");
        const auto wildlife = selected("Which guard rejects too many marmots in a habitat?");
        expect(wildlife.size() == 8 && wildlife.at(3).at("path") == "src/warren.cpp",
               "a project noun can anchor independently qualified code");
        for (const auto* q : {"Which guard rejects too many workers for a department?",
                              "Which guard never rejects too many questions for a tenant?",
                              "Which guard rejects too many questions for a tenant in src/help.cpp?",
                              "Which guard rejects too many questions for a \"tenant\"?"}) {
            for (const auto& row : selected(q))
                expect(row.at("path").get_ref<const std::string&>().starts_with("src/help"), q);
        }
        for (const auto& row : selected("Which test guard rejects too many questions for a tenant?"))
            expect(row.at("path") != "src/inbox.cpp", "test requests may retrieve tests without a production hint");
    }
}

constexpr auto terminology_question = "Where does the station delete overdue parcels?";

void terminology_sources(Fixture& f) {
    // Short distractors repeat the same nouns. The only passage describing
    // the operation is much longer and uses a different verb.
    for (int i = 0; i < 24; ++i)
        f.write("src/notice" + std::to_string(i) + ".cpp", "// station overdue parcels station overdue parcels\n");
    std::string padding;
    for (int i = 0; i < 72; ++i) padding += "note" + std::to_string(i) + " ";
    f.write("src/guide.md", padding + "\n\nOverdue parcels at the station are removed by `clearShelf`.\n");
    f.write("src/rack.cpp", "void clearShelf() { discard(); }\n");
}

void check_terminology_route(SourceDiscoveryIndex& reader, const RuntimeOptions& binding, bool routed) {
    const auto context = reader.context_at_snapshot(binding, terminology_question).at("context");
    const auto& bodies = context.at("bodies");
    expect(std::any_of(bodies.begin(), bodies.end(), [](const Json& row) {
        return row.at("path") == "src/rack.cpp" && row.at("range_origin") == "referenced-definition";
    }), "term coverage can select an explanation hidden by repeated literal terms");
    if (routed)
        expect(context.at("file_coverage").at("verified_files") == 16 &&
               context.at("file_coverage").at("matching_files_complete") == false,
               "a description and its owner share the original routing budget");
}

void native_definition_sources(Fixture& f) {
    f.write("src/canvas.hpp", "struct Canvas {\n    int normalize_padding(int width) const;\n};\n");
    f.write("src/strokes.cpp", "// The implementation is below.\n"
        "int Canvas::normalize_padding(int width) const\n{\n    return width + 17;\n}\n"
        "int separate() { return 5; }\n");
    f.write("src/header.hpp", "template<class T>\nT decode_channel(T value) {\n    return value;\n}\n");
    f.write("src/only.cpp", "int compute_baseline(int x);\nint different() { return 3; }\n"
        "// int compute_baseline(int x) { return x; }\n");
    f.write("src/chart.hpp", "struct Chart { int size() const; };\n");
    f.write("src/chart.cpp", "int Chart::size() const { return 12; }\n"
        "int MiniChart::size() const { return Chart::size(); }\n"
        "int drawing::Ink::size() const { return 9; }\n");
    for (int i = 0; i < 6; ++i)
        f.write("src/shape" + std::to_string(i) + ".cpp",
                "int Shape" + std::to_string(i) + "::size() const { return 42; }\n"
                "int Brush::scale(Unit" + std::to_string(i) + " value) { return value.pixels; }\n");
    for (int i = 0; i < 20; ++i)
        f.write("src/notes" + std::to_string(i) + ".txt",
                "Where is normalize padding implemented? normalize_padding normalize padding\n");
}

void check_native_definitions(SourceDiscoveryIndex& reader, const RuntimeOptions& binding, bool routed) {
    const auto windows = [&](const char* question) {
        const auto response = reader.context_at_snapshot(binding, question);
        const auto& context = response.at("context");
        if (routed) expect(context.at("file_coverage").at("verified_files").get<int>() <= 16,
                           "native candidates must spend ordinary file slots");
        auto rows = Json::array();
        for (const auto& body : context.at("bodies"))
            if (body.at("range_origin") == "named-declaration-window") rows.push_back(body);
        return rows;
    };
    for (const auto* query : {"Where is normalize_padding implemented?", "Where is normalize padding defined?",
                              "Which file implements normalize_padding?", "Find the definition of normalize_padding",
                              "Where is normalize padding implemented in src/strokes.cpp?"}) {
        const auto result = windows(query);
        expect(result.size() == 1 && result[0].at("path") == "src/strokes.cpp" && result[0].at("start_line") == 2 &&
               result[0].at("text") == "int Canvas::normalize_padding(int width) const\n{\n    return width + 17;\n}\n",
               "definition search must show the actual C++ body, not a prototype or the following function");
    }
    const auto header = windows("Where is decode_channel implemented?");
    expect(header.size() == 1 && header[0].at("path") == "src/header.hpp" &&
           header[0].at("text").get<std::string>().starts_with("template<class T>"),
           "a template definition may be in a header");
    for (const auto* query : {"Where is Chart::size implemented?", "Show the definition of `Chart::size()`",
                              "Where is Chart::size defined in src/chart.cpp?"}) {
        const auto result = windows(query);
        expect(result.size() == 1 && result[0].at("path") == "src/chart.cpp" &&
               result[0].at("target_symbol") == "Chart::size" &&
               result[0].at("text") == "int Chart::size() const { return 12; }\n",
               "owner and method must bind together despite namesakes and prototypes");
    }
    for (const auto* query : {"Where is drawing::Ink::size defined?", "Which file implements Ink::size?"}) {
        const auto result = windows(query);
        expect(result.size() == 1 && result[0].at("start_line") == 3,
               "a qualified name must match whole scope components");
    }
    expect(windows("Where is Brush::scale implemented?").empty(),
           "a partial list of overloads must not nominate the first four");
    const auto scoped = windows("Where is Brush::scale implemented in src/shape5.cpp?");
    expect(scoped.size() == 1 && scoped[0].at("path") == "src/shape5.cpp" && scoped[0].at("start_line") == 2,
           "an explicit path must constrain the owner before the location budget");
    for (const auto* query : {"Where is chart::size implemented?", "Where is art::size defined?",
                              "Where is Chart::size defined in src/chart.hpp?", "Where is Chart::size not defined?",
                              "Who calls Chart::size?", "Where is Chart::size or Ink::size implemented?",
                              "Where is Missing::size defined?", "Where is Chart::::size defined?"})
        expect(windows(query).empty(), "a rejected qualification must not fall back to a namesake");
    expect(!native_definition_lead("int MiniChart::size() { return Chart::size(); }", "unit.cpp", "Chart::size") &&
           !native_definition_lead("int size() { return Chart::size(); }", "unit.cpp", "Chart::size"),
           "the owner must occur in the declarator");
    for (const auto* query : {"Where is compute_baseline implemented?", "Where is padding normalize implemented?",
                              "Where is normalize_padding implemented in src/canvas.hpp?",
                              "Where is normalize_padding not implemented?", "Who calls normalize_padding?",
                              "Where is normalize padding implemented in src/missing.cpp?"})
        expect(windows(query).empty(), "unproven native definition or mismatched file constraint");
    expect(!native_definition_lead("int feature_switch();\nint later() { return 1; }", "unit.cpp", "feature_switch") &&
           !native_definition_lead("int feature_switch() { return 0;", "unit.cpp", "feature_switch") &&
           !native_definition_lead("int another() { return feature_switch(); }", "unit.cpp", "feature_switch"),
           "native verification must reject forward declarations, malformed bodies and name mismatches");
}

void direct_native_definitions(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".cpp", ".hpp", ".txt"};
    native_definition_sources(f);
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        check_native_definitions(reader, binding, false);
    }
}

void native_hint_checks(const fs::path& parent) {
    Fixture f(parent);
    // A large function is split after its signature. The test checks the
    // returned bytes as well as the declaration line.
    for (int i = 0; i < 12; ++i)
        f.write("src/log" + std::to_string(i) + ".cpp", "// compute totals wet parcels shelf classify stops\n");
    std::string source = "/*" + std::string(954, 'x') + "*/\nint initial() { return 1; }\n\n"
                         "int compute_totals(int count) {\n"
                         "    int amount = count;\n";
    for (int i = 0; i < 90; ++i) source += "    amount += initial();\n";
    source += "    return amount;\n}\n\n"
              "int process(const Cargo& warehouse) {\n"
              "    return compute_totals(warehouse.crates);\n}\n";
    const auto pieces = chunk_source_syntax(source, "src/delivery.cpp");
    expect(pieces.chunks.size() > 1 && pieces.chunks[0].end == source.find(" {", source.find("compute_totals")),
           "test places the brace in the next native partition");
    f.write("src/delivery.cpp", source);
    f.write("src/unused.cpp", "int compute_totals(int input) { return 0; }\n");
    f.write("src/overloads.cpp",
        "int classify_stops(int count) { return count; }\n"
        "int classify_stops(float count) { return 0; }\n"
        "/*" + std::string(919, 'y') + "*/\nint lookup() { return classify_stops(airport.transit); }\n");
    f.write("src/tests/parcel_test.cpp",
        "void verify() {\n"
        "    expect(choose_bin(parcel), \"wet parcels require a covered shelf\");\n"
        "    // expect(skip_scan(), \"spoiled produce requires a second inspection\");\n"
        "}\n");
    f.write("src/shed.cpp", "bool choose_bin(Parcel p) { return available(p); }\n"
                            "bool skip_scan() { return false; }\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        const auto references = [&](const char* q) {
            const auto ctx = reader.context_at_snapshot(binding, q).at("context");
            Json matches = Json::array();
            for (const auto& row : ctx.at("bodies"))
                if (row.at("role") == "selected" && row.at("range_origin") == "referenced-definition")
                    matches.push_back(row);
            return matches;
        };
        const auto totals = references("How do we compute the warehouse totals for crates?");
        expect(totals.size() == 1 && totals.at(0).at("path") == "src/delivery.cpp" &&
               totals.at(0).at("start_line") == 4 &&
               totals.at(0).at("text").get<std::string>().starts_with(
                   "int compute_totals(int count) {\n    int amount = count;") &&
               totals.at(0).at("text").get<std::string>().size() <= 1024,
               "a local call recovers a complete header across contiguous native partitions");
        expect(references("How do we classify airport stops for transit?").empty(),
               "an overloaded name cannot select a native body by order");
        const auto parcels = references("Why do wet parcels require a covered shelf?");
        expect(parcels.size() == 1 && parcels.at(0).at("path") == "src/shed.cpp" &&
               references("Why does spoiled produce require a second inspection?").empty(),
               "a native test message requires a real unmasked assertion");
    }
}

void call_hint_sources(Fixture& f) {
    f.write("src/canopy.ts", "export const canopy = 'saffronneedle';\n");
    f.write("src/pathway.ts", "import { canopy } from './canopy';\nexport const cover = canopy || 'saffronneedle';\n");
    for (int i = 0; i < 22; ++i)
        f.write("src/form" + std::to_string(i) + ".ts",
            "export const form = 'approves late baggage refunds for overnight ferries';\n"
            "export const text = 'reconcile overdue train coupons';\n");
    f.write("src/tests/boarding.test.ts",
        "import { applyCredit as allowClaim, resetPoint as reset } from '../desk';\n"
        "import { storeMark as keepDraft } from '../missing';\n"
        "test('approves late baggage refunds for overnight ferries', () => {\n"
        "  expect(allowClaim()).toBe(true);\n"
        "});\n"
        "test('clears expired navigation anchors', () => {\n"
        "  expect(reset()).toBe(true);\n"
        "});\n"
        "test('persists unseen runway adjustments', () => {\n"
        "  expect(keepDraft()).toBe(reset());\n"
        "});\n"
        "test('removes discarded boarding passes', () => {\n"
        "  const bin = storage();\n"
        "  const desk = clearBin(bin);\n"
        "  expect(desk.active()).toBe(false);\n"
        "  expect(bin.length).toBe(0);\n"
        "});\n");
    f.write("src/clear.ts", "export function clearBin(bin) { return empty(bin); }\n");
    f.write("src/desk.ts", "export function applyCredit() { return true; }\n"
                           "export function resetPoint() { return true; }\n");
    f.write("src/archive.ts", "export function keepDraft() { return false; }\n"
                             "export function allowClaim() { return false; }\n"
                             "export function applyCredit() { return false; }\n");
    f.write("src/tickets.ts",
        "import { closeTally, depositFunds } from './purse';\n"
        "export function reconcileOverdueTrainCoupons() {\n"
        "  return closeTally();\n"
        "}\n"
        "export function restoreDamagedCoachBookings() {\n"
        "  closeTally();\n"
        "  return depositFunds();\n"
        "}\n");
    f.write("src/purse.ts", "export function closeTally() { return true; }\n"
                            "export function depositFunds() { return 12; }\n");
    f.write("src/boardwalk.ts",
        "import { foldBalance } from './sums';\n"
        "export function monthlyHarborView() { return foldBalance(); }\n");
    f.write("src/sums.ts", "export function foldBalance() { return 17; }\n");
    f.write("src/warehouse.tsx",
        "import { readStamp, placeCarton } from './loading';\n"
        "export function restoreDamagedParcelLabels() {\n  return readStamp();\n}\n"
        "export function unloadMorningCargoTrucks() {\n  return placeCarton({ size: 2 });\n}\n");
    f.write("src/loading.ts",
        "import { lookup } from './provider';\n"
        "// export const readStamp = stale;\n"
        "export const readStamp: Reader<Stamp> = lookup;\n"
        "export function placeCarton(\n  { size, format = (n: number) => String(n) }: Options,\n"
        "  seen: Set<string> = new Set(),\n) {\n  return format(size);\n}\n");
}

void check_call_hints(SourceDiscoveryIndex& reader, const RuntimeOptions& binding, bool routed) {
    const auto definitions = [&](const char* question, bool restricted = false) {
        const auto response = restricted ? reader.selected_context_at_snapshot(binding, question)
                                         : reader.context_at_snapshot(binding, question);
        const auto& ctx = response.at("context");
        if (routed) expect(response.at("results").at(0).at("file_coverage").at("verified_files").get<int>() <= 16,
                           "a resolved helper shares the existing file window");
        std::vector<std::string> paths;
        for (const auto& row : ctx.at("bodies"))
            if (row.at("role") == "selected" && row.at("range_origin") == "referenced-definition") {
                expect(row.at("span_hash") == fnv1a64(row.at("text").get<std::string>()), "bound declaration hash");
                paths.push_back(row.at("path").get<std::string>());
            }
        return paths;
    };
    const auto overlap = reader.context_at_snapshot(binding, "saffronneedle").at("context").at("bodies");
    expect(overlap.size() == 2 && std::count_if(overlap.begin(), overlap.end(), [](const Json& row) {
        return row.at("path") == "src/canopy.ts" && row.at("role") == "selected" && row.value("also_related", false);
    }) == 1, "keep the text priority of a deduplicated whole import");
    const auto* test = "Which code approves late baggage refunds for overnight ferries?";
    const auto* caller = "Which helper can reconcile overdue train coupons?";
    expect(definitions(test) == std::vector<std::string>{"src/desk.ts"},
           "an aliased test call must point to the imported owner, despite a namesake");
    expect(definitions("What clears expired navigation anchors?") == std::vector<std::string>{"src/desk.ts"} &&
           definitions("Which code persists unseen runway adjustments?").empty(),
           "a second alias is distinct from an unresolved import and another call on the same line");
    expect(definitions("What removes discarded boarding passes?") == std::vector<std::string>{"src/clear.ts"},
           "a setup accessor does not displace the producer of the asserted object");
    expect(definitions(caller) == std::vector<std::string>{"src/purse.ts"},
           "the only resolved operation of a matching caller can locate the implementation");
    const auto* spoken = "Which dependency supports the compact monthly harbor view workflow?";
    expect(definitions(spoken) == std::vector<std::string>{"src/sums.ts"} &&
           definitions(spoken, true).empty(),
           "a contiguous name identifies a verified helper in a longer dependency question");
    expect(definitions("Which dependency supports the compact view monthly harbor workflow?").empty(),
           "reordered terms cannot use the complete-name exception");
    for (const auto& [question, declaration] : {
            std::pair{"Which helper can restore damaged parcel labels?", "export const readStamp:"},
            std::pair{"Which helper can unload morning cargo trucks?", "export function placeCarton("}}) {
        const auto answer = reader.context_at_snapshot(binding, question);
        const auto& bodies = answer.at("context").at("bodies");
        expect(std::any_of(bodies.begin(), bodies.end(), [&](const Json& body) {
            return body.at("path") == "src/loading.ts" && body.at("role") == "selected" &&
                   body.at("range_origin") == "referenced-definition" &&
                   body.at("text").get_ref<const std::string&>().starts_with(declaration);
        }), declaration);
        expect(definitions(question, true).empty(), "a typed binding cannot widen selected-only retrieval");
    }
    expect(definitions("Which helper can restore damaged coach bookings?").empty(),
           "two different operations in one caller cannot establish a unique helper");
    expect(definitions(caller, true).empty(), "selected-only refresh cannot follow a call");
    expect(definitions("Which helper never reconciles overdue train coupons?").empty(),
           "negation does not imply a dependency");
}

void call_hint_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions.push_back(".ts");
    f.options.profile.source_fact_extensions.push_back(".tsx");
    call_hint_sources(f);
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        check_call_hints(reader, binding, false);
    }
    expect(reader_source_graph(binding)->unique_call_owner("reconcileOverdueTrainCoupons", "src/tickets.ts", 2),
           "one caller owns the observed invocation");
    f.write("src/annex.ts",
        "import { depositFunds } from './purse';\n"
        "export function reconcileOverdueTrainCoupons() { return depositFunds(); }\n");
    f.publish();
    const auto other = load_source_graph(f.options);
    expect(!other.unique_call_owner("reconcileOverdueTrainCoupons", "src/tickets.ts", 2) &&
           !other.unique_call_owner("reconcileOverdueTrainCoupons", "src/annex.ts", 2),
           "a namesake outside a caller window makes the unqualified helper ambiguous");
    f.write("src/annex.ts",
        "import { depositFunds } from './missing';\n"
        "export function reconcileOverdueTrainCoupons() { return depositFunds(); }\n");
    f.publish();
    // An import with no local target can have no call row at all. The
    // declaration index must still veto an unqualified helper suggestion.
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    SourceDiscoveryIndex ambiguous(binding, f.base / "cache");
    const auto answer = ambiguous.context_at_snapshot(binding, "Which helper can reconcile overdue train coupons?");
    const auto& bodies = answer.at("context").at("bodies");
    expect(std::none_of(bodies.begin(), bodies.end(), [](const Json& body) {
        return body.at("path") == "src/purse.ts" && body.at("range_origin") == "referenced-definition";
    }), "unresolved calls cannot make a competing owner disappear");
}

// These descriptions deliberately avoid the function names. A single
// matching caller is useful only when the body corroborates the actions.
void behavior_sources(Fixture& f) {
    f.write("src/north.ts", "export function refineBlossom(value: string) {\n"
            "  return value.trim().split(',').filter(Boolean);\n}\n"
            "export function nextDoor() { return 0; }\n");
    f.write("src/south.ts", "export function takeBlossom(value: string) {\n"
            "  return value.trim().split(',').filter(Boolean);\n}\n");
    f.write("src/board.ts", "import { refineBlossom } from './north';\n"
            "export function cedarReport(input: string) { return refineBlossom(input); }\n");
    f.write("src/mockup.ts", "export function sampleForm(value: string) {\n"
            "  const note = \"value.trim().split(',').filter(Boolean)\";\n"
            "  // value.trim().split(',').filter(Boolean)\n  return value;\n}\n");
    for (int i = 0; i < 21; ++i)
        f.write("src/card" + std::to_string(i) + ".ts",
                "const caption = 'cedar strip whitespace omit empty entries after splitting trimmed filtering values';\n");
}

void check_behavior_route(SourceDiscoveryIndex& reader, const RuntimeOptions& binding, bool routed) {
    const auto* question = "Where does cedar strip whitespace and omit empty entries after splitting?";
    const auto result = reader.context_at_snapshot(binding, question);
    const auto& context = result.at("context");
    if (routed) expect(context.at("file_coverage").at("verified_files") == 16,
                       "behavioral clues share the file window");
    const auto references = [](const Json& value) {
        std::vector<Json> found;
        for (const auto& body : value.at("context").at("bodies"))
            if (body.at("range_origin") == "referenced-definition") found.push_back(body);
        return found;
    };
    const auto found = references(result);
    expect(found.size() == 1 && found[0].at("path") == "src/north.ts" &&
           found[0].at("start_line") == 1 && found[0].at("end_line") == 3 &&
           found[0].at("text").get<std::string>().find("trim().split(") != std::string::npos &&
           found[0].at("span_hash") == fnv1a64(found[0].at("text").get<std::string>()),
           "the unique caller separates two matching bodies and the excerpt stops before the neighbor");
    const auto literal = reader.context_at_snapshot(binding,
        "Where is whitespace trimmed before splitting and filtering cedar values?");
    const auto& selected = literal.at("results")[0].at("candidates");
    const auto north = [](const Json& row) { return row.at("path") == "src/north.ts"; };
    expect(std::count_if(selected.begin(), selected.end(), north) == 1 &&
           std::find_if(selected.begin(), selected.end(), north) - selected.begin() < 4,
           "an existing excerpt covering the verified subject keeps its bytes and gains priority only once");
    expect(references(reader.selected_context_at_snapshot(binding, question)).empty(),
           "a selected-only query cannot consult the behavior index");
    expect(references(reader.context_at_snapshot(binding,
        "Where does spruce strip whitespace and omit empty entries after splitting?")).empty(),
        "equally supported bodies cancel a behavioral clue");
}

void behavior_subject_checks(const fs::path& parent) {
    Fixture f(parent);
    const auto guard = "bool acceptJsonIdentifier(Text value) {\n"
                       "  if (value.empty() || value.size() > 80) return false;\n  return true;\n}\n";
    const auto lookup = "bool lookupCell(const Row& row, Text key) {\n"
                        "  return row.is_object() && row.contains(key);\n}\n";
    // Force the lexical window to fill before either definition. A complete
    // in-window declaration keeps its original range origin by design.
    for (int i = 0; i < 12; ++i)
        f.write("src/card" + std::to_string(i) + ".cpp",
            "const char* help = \"rejects empty excessively long structured JSON browser label workspace look properties object\";\n");
    f.write("src/policy.cpp", guard);
    f.write("src/workspaces.cpp", lookup);
    f.write("src/other.cpp", "bool checkId(Text value) { return value.empty() || value.size() > 80; }\n"
            "bool saveJsonIdentifier(Text value) { return true; }\n");
    f.write("src/projects.cpp", "bool inspectData(const Json& row) { return fs::exists(row.path()); }\n"
            "bool workspaceStatus(Text path) { if (path.empty() || !fs::exists(path)) return false; return true; }\n");
    const auto check = [&](bool unique) {
        f.publish();
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(binding);
        SourceDiscoveryIndex reader(binding, f.base / "role-cache");
        const auto referenced = [&](std::string_view question, std::string_view path) {
            const auto result = reader.context_at_snapshot(binding, std::string(question));
            for (const auto& row : result.at("context").at("bodies")) {
                if (row.at("range_origin") != "referenced-definition") continue;
                expect(row.at("path").get_ref<const std::string&>() == path &&
                       row.at("span_hash") == fnv1a64(row.at("text").get<std::string>()),
                       "a subject must select the verified owner");
                return true;
            }
            return false;
        };
        expect(referenced("What rejects an empty or excessively long structured label?", "src/policy.cpp") == unique,
               "a compound subject must agree with the guard and have a unique owner");
        expect(referenced("Where does the workspace look for properties in a JSON object?", "src/workspaces.cpp") == unique,
               "a weak operation pair requires a distinct local subject and no competing declaration");
        expect(!referenced("What rejects an empty or excessively long browser label?", ""),
               "common guards cannot establish a missing subject");
        expect(!referenced("Where is the JSON file for projects handled?", "") &&
               !referenced("Where does a project reject an HTTP file?", ""),
               "two nouns or two common checks cannot establish a behavior");
    };
    check(true);
    f.write("src/backup.cpp", guard);
    f.write("src/workspace.cpp", lookup);
    check(false);
}

void behavior_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions.push_back(".ts");
    behavior_sources(f);
    f.publish();
    const auto file = f.options.out_root / kSourceGlossaryFile;
    expect(read_file(file).find("\tcedarReport\trefineBlossom\t") != std::string::npos,
           "a resolved caller is bound to the declaration");
    for (int i = 0; i < 2; ++i) {
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(f.options);
        SourceDiscoveryIndex reader(binding, f.base / "behavior-cache");
        check_behavior_route(reader, binding, false);
    }
    f.write("src/mirror.ts", "import { refineBlossom } from './north';\n"
            "export function cedarReport(input: string) { return refineBlossom(input); }\n");
    f.publish();
    expect(read_file(file).find("\tcedarReport\trefineBlossom\t") == std::string::npos,
           "different callers with identical names invalidate the unique context");
    const auto masked = [](const std::string& part) {
        auto expected = part;
        for (auto& c : expected) if (c != '\n') c = ' ';
        return expected;
    };
    for (const std::string part : {"/* a\nb */", "// text\r", "\"a\\\"b\"", "'a\\'b'", "`one\n\\`two`",
                                   "  # hidden", "\"\"''/**/", "\"café\""}) {
        const auto input = "keep\n" + part + "\nnext";
        const auto expected = "keep\n" + masked(part) + "\nnext";
        expect(source_code_only(input) == expected && behavior_code(input) == expected,
               "prose must preserve byte offsets and newlines without hiding adjacent code");
    }
    const auto prose = behavior_code("/* if (x.front() == '/') */\n"
            "const char* s = \"x.front() == '0' or x.trim().split()\";\n");
    expect(source_behavior(prose) == 0, "comments and quoted samples supply no body evidence");
    expect(source_behavior(behavior_code("int trim() { return 1; }")) == 0,
           "a declarator alone cannot prove an operation");
    const auto predicate = source_behavior(behavior_code(
        "bool check(string v) { return v.StartsWith('/') || v.Any(char.IsControl); }"));
    expect(behavior_score(requested_behavior("Does this detect a leading slash?"), predicate) > 0 &&
           behavior_score(requested_behavior("Does this reject a slash and control characters?"), predicate) > 0,
           "character predicates and method groups provide operation evidence");
    expect(behavior_score(requested_behavior("Which suffix ends in a slash?"),
               source_behavior(behavior_code("bool check(Text v) { return v.ends_with(\"/\"); }"))) > 0,
           "a one-character string passed to a suffix predicate supplies the separator class");
    expect(behavior_score(requested_behavior("Does this detect a leading slash?"),
               source_behavior(behavior_code("bool check(Text v) { return v.startsWith('/' + dir); }"))) == 0 &&
           source_behavior(behavior_code("int x() { /* p.starts_with('/') */ display('/'); return 0; }")) == 0,
           "unrelated calls, expressions and commented predicates do not label separators");
    expect(requested_behavior("Which command prints the result?") == 0 &&
           requested_behavior("Which command-line option prints the result?") != 0,
           "a bare command does not imply argument processing");
    const auto guard = source_behavior(behavior_code("bool check(Text v) { return v.front() >= '0' && v.front() <= '9'; }"));
    expect(behavior_score(requested_behavior("How are leading digits rejected?"), guard) > 0,
           "a comparison can contribute a character class");
    expect(behavior_score(requested_behavior("Why is a leading slash rejected?"), guard) == 0,
           "a numeric predicate cannot substantiate a path separator");
}

// No fixture source needs a special profile or a list of synonyms. The
// expansion comes only from this publication's masked inputs.
void python_implementation_checks(const fs::path& parent) {
    const auto ordinary = python_lead("def make_box():\n    'Seal a crate.'\n    return 3\n", "make_box");
    expect(ordinary.doc_end && ordinary.statement > ordinary.doc_end, "a short docstring is not executable code");
    for (const auto* spelling : {"f\"show {count}\"", "b'bytes'", "value = 'sample'"}) {
        const auto text = std::string("def make_box(count):\n    ") + spelling + "\n    return 3\n";
        const auto lead = python_lead(text, "make_box");
        expect(lead.name_end && !lead.doc_end && lead.statement == text.find(spelling),
               "bytes, expressions and assigned strings do not qualify as documentation");
    }
    expect(!python_lead("def wrong_name():\n    pass\n", "make_box").name_end &&
           !python_lead("def make_box(:\n    pass\n", "make_box").name_end &&
           !python_lead(std::string(4097, 'x'), "make_box").name_end,
           "a missing, malformed or oversized signature supplies no declaration");

    Fixture f(parent);
    f.options.profile.source_fact_extensions.push_back(".py");
    const std::string title = "@tracked\r\nasync def prepare_return_manifest(\r\n"
        "    crate: tuple[int, int] = coordinates(0, 0),\r\n) -> dict[str, int]:\r\n";
    const std::string note = "    r\"\"\"Organize fragile parcels into numbered bins.\r\n    " +
        std::string(920, 'x') + "\r\n    \"\"\"\r\n";
    const std::string body = "    # Loading begins here.\r\n    return arrange(crate)\r\n";
    const auto code = title + note + body;
    const auto lead = python_lead(code, "prepare_return_manifest");
    expect(lead.header == code.find("async def") && lead.doc_begin == code.find("r\"\"\"") &&
           lead.statement == code.find("return arrange"), "decorators, annotation, raw docs and comments retain byte positions");
    f.write("src/packing.py", code);
    f.write("src/ledger.py", "def inspect_cargo_ledger(n: int = capacity()) -> tuple[int, int]:\n    return n, n\n");
    f.write("src/harbor.py", "def choose_lane(value: int) -> int:\n"
            "    \"\"\"Separate refrigerated shipments from fragile consignments.\n"
            "    " + std::string(1400, 'x') + "\n    \"\"\"\n    return value + 1\n\n"
            "def next_lane():\n    return 1234\n");
    for (int n = 0; n < 101; ++n) {
        f.write("src/panel" + std::to_string(n) + ".py",
                "# Where does the code open the cargo ledger? Cargo ledger open.\n"
                "# prepare_return_manifest prepare_return_manifest\n");
    }
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    const auto exact = "Where is prepare_return_manifest defined?";
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "python-cache");
        const auto response = reader.context_at_snapshot(binding, exact);
        const auto& bodies = response.at("context").at("bodies");
        const auto& head = bodies.at(0);
        const auto& step = bodies.at(1);
        expect(head.at("path") == "src/packing.py" && head.at("range_origin") == "named-declaration-window" &&
               head.at("text").get<std::string>().starts_with(title), "an uncalled function has its own verified declaration");
        expect(step.at("path") == head.at("path") && step.at("range_origin") == "implementation-detail" &&
               step.at("text") == "    return arrange(crate)\r\n" && step.at("start_line") == 9 &&
               step.at("end_line") == 9 && step.at("byte_start") >= head.at("byte_end") &&
               step.at("span_hash") == fnv1a64(step.at("text").get<std::string>()),
               "long documentation leaves a separate exact first statement");
        const auto natural = reader.context_at_snapshot(binding, "Where does the code open the cargo ledger?");
        const auto& excerpts = natural.at("context").at("bodies");
        expect(std::any_of(excerpts.begin(), excerpts.end(), [](const Json& item) {
            return item.at("path") == "src/ledger.py" && item.at("text").get<std::string>().find("return n, n") != std::string::npos;
        }), "a typed function with a nested default survives lexical saturation");
        const auto prose = reader.context_at_snapshot(binding, "How does the code separate refrigerated shipments?");
        const auto& details = prose.at("context").at("bodies");
        expect(std::any_of(details.begin(), details.end(), [](const Json& item) {
            return item.at("path") == "src/harbor.py" && item.at("range_origin") == "implementation-detail" &&
                   item.at("role") == "related" && item.at("start_line") == 5 && item.at("end_line") == 5 &&
                   item.at("text") == "    return value + 1\n";
        }), "a matching docstring reaches only the first statement of its own function");
        const auto partial = reader.selected_context_at_snapshot(binding, exact);
        for (const auto& item : partial.at("context").at("bodies"))
            expect(item.at("range_origin") != "named-declaration-window" && item.at("range_origin") != "implementation-detail",
                   "selected-only refresh does not follow a glossary start");
    }
    f.write("src/mirror.py", code);
    f.publish();
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    SourceDiscoveryIndex ambiguous(binding, f.base / "python-cache");
    const auto response = ambiguous.context_at_snapshot(binding, exact);
    for (const auto& item : response.at("context").at("bodies"))
        expect(item.at("range_origin") != "named-declaration-window", "ambiguous Python names have no preferred owner");
}

void compound_subject_checks(const fs::path& parent) {
    Fixture f(parent);
    for (int i = 0; i < 100; ++i) {
        f.write("src/panel" + std::to_string(i) + ".cpp",
                "// Sort lunar crates. Sort lunar crates. Sort lunar crates.\n"
                "// Move copper parcel labels. Move copper parcel labels.\n");
    }
    f.write("src/dock.cpp", "int inspectLunarCrates(int n) { return n + 1; }\n"
                            "int copperParcelLabelsAsync(int n) { return n + 2; }\n");
    const auto check = [&](bool unique) {
        f.publish();
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(f.options);
        SourceDiscoveryIndex reader(binding, f.base / "compound-cache");
        const auto found = [&](const std::string& question) {
            const auto result = reader.context_at_snapshot(binding, question);
            const auto& rows = result.at("results").at(0).at("candidates");
            expect(rows.size() == 8, "compound subjects share the lexical candidate budget");
            return std::any_of(rows.begin(), rows.end(), [](const Json& row) {
                return row.at("path") == "src/dock.cpp" || row.at("path") == "src/mirror.cpp";
            });
        };
        expect(found("Where does the code sort lunar crates?") == unique, "a unique compound subject can recover a different verb");
        expect(found("Where does the code move copper parcel labels?"), "an outer qualifier can follow the compound subject");
        expect(!found("Where does the code sort crates lunar?") &&
               !found("Where does the code move copper parcel or parcel labels?") &&
               !found("Where does the code sort lunar and crates?") &&
               !found("Where does the code sort \"lunar crates\"?"),
               "reversed words, disjoint pairs and exact literals stay on their original route");
    };
    check(true);
    f.write("src/mirror.cpp", "int weighLunarCrates(int n) { return n; }\n");
    check(false);
}

void documented_boundary_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions.push_back(".ts");
    const std::string prefix = "const padding = '" + std::string(295, 'x') + "';\n";
    const std::string note = "/** Divides seasonal\n * merchandise into pallets. */";
    const std::string header = "export function assembleLoad() {\n";
    const std::string body = header + "  return '" + std::string(780, 'x') + "';\n}\n";
    const auto check = [&](std::string comment, std::string gap, bool joined, bool separate = false) {
        const auto source = prefix + comment + gap + body;
        const auto parts = chunk_source_syntax(source, "src/pier.ts");
        expect(parts.chunks.size() == 2 && parts.chunks[0].end <= source.find(header),
               "fixture keeps the declaration outside the lexical hit");
        f.write("src/pier.ts", source);
        f.publish();
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(f.options);
        for (int pass = 0; pass < 2; ++pass) {
            SourceDiscoveryIndex reader(binding, f.base / "boundary-cache");
            const auto answer = reader.context_at_snapshot(binding, "Where does the code divide seasonal merchandise?");
            const auto& result = answer.at("context").at("bodies").at(0);
            const auto& text = result.at("text").get_ref<const std::string&>();
            expect(result.at("path") == "src/pier.ts" && result.at("span_hash") == fnv1a64(text) &&
                   text.size() <= 1024 && text.starts_with(prefix + comment), "the entire verified lexical span survives");
            if (separate) {
                const auto& bodies = answer.at("context").at("bodies");
                expect(std::count_if(bodies.begin(), bodies.end(), [&](const Json& entry) {
                    return entry.at("text").get_ref<const std::string&>().find(header) != std::string::npos;
                }) == 1, "a declaration already selected from the glossary is shown once");
            }
            expect(text.ends_with(header) == joined, "only a directly attached current description brings its declaration");
            if (joined) expect(result.at("start_line") == 1 && result.at("end_line") == std::count(text.begin(), text.end(), '\n'),
                               "a joined header has exact line coordinates");
        }
    };
    check(note, "\n", true);
    check("// Seasonal merchandise.", "\r\n", true);
    check("// Divides seasonal merchandise into pallets.", "\r\n", false, true);
    check(note, "\n\n", false);
    check("/** Historical example of dividing seasonal merchandise. */", "\n", false);
    check("/** Seasonal seasonal seasonal. */", "\n", false);
}

void glossary_sources(Fixture& f) {
    f.write("README.md", "# Warehouse\n\nDeferred Boarding Permit (DBP)\n"
            "| `placeTray` | Frozen consignments are diverted during weekend closures. |\n"
            "Retired `oldSlot` logged stranded passengers.\n"
            "> `skipSlot` logs separated shipments.\n"
            "```text\n`fakeSlot` prints thermal envelopes.\n```\n"
            "`pickDesk` issues visitor wristbands.\n`pickDesk` locks unattended vehicles.\n"
            "Distant Area Supervisor (DAS)\nDelayed Animal Shipment (DAS)\n"
            "Yellow Paper Card (XYZ)\n");
    std::string warehouse = "// " + std::string(900, 'x') + "\nexport function issueDbp(\n"
            "    desk: { code: string; access: number },\n"
            "    count: number,\n"
            "): { tag: number; valid: boolean } {\n"
            "    const badge = mint(desk, count);\n";
    for (int i = 0; i < 70; ++i) warehouse += "    badge.touch();\n";
    warehouse += "    return badge;\n}\n";
    const auto parts = chunk_source_syntax(warehouse, "src/warehouse.ts");
    expect(parts.chunks.size() > 1 && parts.chunks[0].end == warehouse.find("): { tag") + 1,
           "the return annotation starts in the next projection");
    f.write("src/warehouse.ts", warehouse +
            "export function placeTray() { return redirect(); }\n"
            "export function oldSlot() {}\nexport function skipSlot() {}\n"
            "export function fakeSlot() {}\nexport function pickDesk() {}\n"
            "export function tryDas() {}\nexport function issueXyz() {}\n");
    f.write("src/claims.ts",
            "// Scans unclaimed parcels before closing.\n"
            "export function flagItems() { return mark(); }\n"
            "// Deprecated rule approves medical refunds.\nexport function approveItem() {}\n");
    f.write("src/handbook.ts", "export function punchCard() { return punch(); }\n"
            "export function tearCard() {}\nexport function issueCard() {}\n"
            "export function prepareDesk() {}\n");
    f.write("src/private.ts", "// Excludeddescription token = \"" + std::string("sk-") + std::string(64, 'Q') +
            "\";\nexport function processOrder() {}\n");
    f.write("src/tests/cards.test.ts", "import { punchCard, tearCard, issueCard, prepareDesk } from '../handbook';\n"
            "it('issues weekend passenger discounts', () => {\n  prepareDesk();\n"
            "  expect(pricing.discount()).toEqual(2);\n});\n"
            "it('confirms evening commuter transfers', () => {\n  punchCard();\n});\n"
            "it('validates return journey vouchers', () => {\n  const check = punchCard();\n"
            "  expect(check.valid).toEqual(true);\n});\n"
            "test('stores canceled passenger bookings', () => {\n  tearCard();\n  issueCard();\n});\n");
    for (int i = 0; i < 25; ++i)
        f.write("src/help" + std::to_string(i) + ".ts",
                "const note = 'issue deferred boarding permit';\n");
}

void check_glossary_route(SourceDiscoveryIndex& reader, const RuntimeOptions& binding, bool routed) {
    const auto context = reader.context_at_snapshot(binding,
        "Where does the code issue the deferred boarding permit?").at("context");
    if (routed)
        expect(context.at("file_coverage").at("verified_files") == 16, "term evidence shares the file budget");
    const auto& bodies = context.at("bodies");
    expect(std::any_of(bodies.begin(), bodies.end(), [](const Json& body) {
        const auto& text = body.at("text").get_ref<const std::string&>();
        return body.at("path") == "src/warehouse.ts" && body.at("range_origin") == "referenced-definition" &&
               text.starts_with("export function issueDbp(") && text.find("mint(desk, count)") != text.npos &&
               text.size() <= 1024 && body.at("span_hash") == fnv1a64(text);
    }), "spelled out initials recover a split typed declaration despite competing literal matches");
}

void glossary_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    glossary_sources(f);
    f.publish();
    const auto file = f.options.out_root / kSourceGlossaryFile;
    const auto index = read_file(file);
    expect(index.find("issueDbp\tdeferred boarding permit") != index.npos, "confirmed initials");
    expect(index.find("placeTray\tfrozen consignments") != index.npos, "terms from a current guide");
    expect(index.find("flagItems\tscans unclaimed") != index.npos, "comment on the definition");
    expect(index.find("punchCard\tconfirms evening") != index.npos &&
           index.find("punchCard\tvalidates return") != index.npos,
           "two test subjects stay separate even when they point to one definition");
    expect(index.find("excludeddescription") != index.npos && index.find("weekend passenger") == index.npos,
           "retain literal description and exclude incidental setup calls");
    for (const auto name : {"pickDesk", "skipSlot", "fakeSlot", "oldSlot", "approveItem",
                            "tearCard", "issueCard", "prepareDesk", "tryDas", "issueXyz"})
        expect(index.find(std::string(name) + "\t\n") != index.npos, "ambiguous or obsolete hints are ignored");
    for (int pass = 0; pass < 2; ++pass) {
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(f.options);
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        check_glossary_route(reader, binding, false);
    }
    {
        std::ofstream corrupt(file, std::ios::binary | std::ios::app);
        corrupt << "1\t3\tpretendMethod\tabandoned boarding pass\n";
        corrupt.close();
        rejected([&] { (void)GeneratedSnapshot::load(f.options); });
    }
    // The same names survive, but an obsolete expansion must not survive
    // a publication change or a reader reconstructed from the disk cache.
    f.write("README.md", "# Warehouse\n\nDeferred Boarding Permit (DBP) is obsolete.\n");
    f.publish();
    expect(read_file(file).find("deferred boarding") == std::string::npos, "removed expansion is not carried over");
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    SourceDiscoveryIndex reader(binding, f.base / "cache");
    const auto result = reader.context_at_snapshot(binding,
        "Where does the code issue the deferred boarding permit?").at("context");
    for (const auto& body : result.at("bodies"))
        expect(body.at("range_origin") != "referenced-definition", "no term survives a change in meaning");
}

void project_terminology_checks(const fs::path& parent) {
    Fixture f(parent);
    auto& extensions = f.options.profile.source_fact_extensions;
    extensions.insert(extensions.end(), {".md", ".tsx", ".ts", ".py", ".cs"});
    f.write("src/tests/depot.test.ts",
        "it(\"keeps a passenger's reserved quiet seat\", () => {\n"
        "    const item = arrangeInput();\n"
        "    expect(attachTag(item)).toEqual(buildResult());\n"
        "});\n"
        "test('sorts orange crates before loading', async () => {\n"
        "    const packet = await sealBox(prepareBox());\n"
        "    expect(packet.label).toBeDefined();\n"
        "});\n"
        "it('reports missing locker combinations', () => { expect(recoverPin()).toEqual(1); expect(loadPin()).toEqual(2); });\n"
        "it('prints abandoned boarding receipts', () => { show('copyStub()'); });\n"
        "it('settles overdue fares without charging twice', () => { expect(clearBalance()).toBe(true); });\n"
        "it('stores overnight coach reservations', () => { return assignRow(); });\n"
        "it('groups delayed platform announcements', () => { return broadcastNews(); });\n");
    f.write("src/tags.tsx",
        "export function arrangeInput() { return 1; }\n"
        "export function attachTag({token}: {token: (x: string) => void;}) { token('ok'); }\n");
    f.write("src/order.ts", "export const sealBox = (box) => box;\n");
    f.write("src/others.ts",
        "export function buildResult() { return 1; }\n"
        "export function prepareBox() { return 2; }\n"
        "export function recoverPin() { return 3; }\n"
        "export function loadPin() { return 4; }\n"
        "export function copyStub() { return 5; }\n");
    f.write("src/rows.ts", "export function assignRow() { allocate(); }\n");
    f.write("src/cash.ts", "export function clearBalance() { return deposit(); }\n");
    f.write("src/tests/return.test.ts",
        "test('acknowledges returned library books', async () => { let seen;\n"
        "  await recordItem(async (key, item) => { seen = { key, item }; }, args);\n"
        "  assert.equal(seen.item, value); });\n"
        "test('tracks missing library books', () => { let seen;\n"
        "  recordItem((item) => { other = item; }); expect(seen.value).toBe(1); });\n"
        "test('reports damaged library books', () => { let seen;\n"
        "  recordItem((seen) => { seen = data; }); expect(seen.value).toBe(1); });\n"
        "test('counts borrowed library books', () => { let seen;\n"
        "  recordItem((item) => { seen = item; }); seen = data; expect(seen.value).toBe(1); });\n");
    f.write("src/return.ts", "export async function recordItem(cb, arg) { await cb(arg); }\n");
    f.write("src/north.ts", "export function broadcastNews() { send(); }\n");
    f.write("src/south.ts", "export function broadcastNews() { send(); }\n");
    // A popular helper is mentioned many more times than we can inspect.
    for (int i = 0; i < 70; ++i)
        f.write("src/uses" + std::to_string(i) + ".ts",
                "function consume() { attachTag(data); broadcastNews(); }\n");
    f.write("src/doc.md", "| `QueueDesk` | Returns luggage waiting near arrivals. |\n"
                          "| Old collection | `FalseOwner` | Stores outstanding package deliveries. |\n");
    f.write("src/desk.cs", "public sealed class QueueDesk\n{\n}\n");
    f.write("src/spare.cs", "public sealed class FalseOwner\n{\n}\n");
    f.write("src/tests/test_cabin.py",
            "def test_pets_board_in_separate_carriers():\n"
            "    assert check_ticket(data)\n\n"
            "def test_seats_cannot_overlap():\n"
            "    assert compare_zones(data)\n");
    f.write("src/tests/test_guide.py",
            "\"\"\"\ndef test_claims_held_until_sunset():\n    assert compare_zones(data)\n\"\"\"\n");
    f.write("src/check.py", "def check_ticket(data):\n    return True\n");
    f.write("src/other.py", "def compare_zones(data):\n    return False\n");
    // Keep the sixth lexical description even when other documents contain
    // more distinct query terms, scattered across unrelated sentences.
    for (int i = 0; i < 5; ++i)
        f.write("src/sign" + std::to_string(i) + ".md",
                "Spare badges assigned to returning visitors. Spare badges assigned to returning visitors.\n");
    f.write("src/visitor.md", "Returning visitors collect spare badges through `grantPass`.\n");
    f.write("src/gate.cpp", "void grantPass() { print(); }\n");
    for (int i = 0; i < 6; ++i) {
        std::string text = "Assigned seats for visitors. Spare badges for staff. Returning luggage.\n";
        while (text.size() < 860) text += "Daily train information.\n";
        f.write("src/display" + std::to_string(i) + ".md", text);
    }
    terminology_sources(f);
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        check_terminology_route(reader, binding, false);
        const auto references = [&](const char* q) {
            const auto context = reader.context_at_snapshot(binding, q).at("context");
            std::map<std::string, std::string> selected;
            for (const auto& body : context.at("bodies"))
                if (body.at("range_origin") == "referenced-definition" && body.at("role") == "selected")
                    selected.emplace(body.at("path").get<std::string>(), body.at("text").get<std::string>());
            return selected;
        };
        const auto tags = references("How is a passenger's reserved quiet seat kept?");
        expect(tags.size() == 1 && tags.contains("src/tags.tsx") &&
               tags.at("src/tags.tsx").find("attachTag(") != std::string::npos &&
               tags.at("src/tags.tsx").find("arrangeInput(") != std::string::npos,
               "a busy test helper retains its adjacent input producer and typed definition");
        expect(references("How are orange crates sorted before loading?").contains("src/order.ts"),
               "one producer of an asserted local value can supply a project term");
        expect(references("Where are missing locker combinations reported?").empty() &&
               references("Where are abandoned boarding receipts printed?").empty() &&
               references("Which code groups delayed platform announcements?").empty(),
               "ambiguous assertions, quoted calls and tied popular definitions do not pick an owner");
        expect(references("Where are overnight coach reservations stored?").contains("src/rows.ts"),
               "a test ends at its own closing brace");
        expect(references("Which code acknowledges returned library books?").contains("src/return.ts") &&
               references("Which code tracks missing library books?").empty() &&
               references("Which code reports damaged library books?").empty() &&
               references("Which code counts borrowed library books?").empty(),
               "an assertion must observe a single callback write to its own local");
        expect(references("How are overdue fares settled without charging twice?").contains("src/cash.ts") &&
               references("How are overdue fares settled without charging once?").empty() &&
               references("How do we settle overdue fares without using the deposit method?").empty(),
               "a literal constraint requires the same ending and an independently matching subject");
        expect(references("Which code returns luggage waiting near arrivals?").contains("src/desk.cs") &&
               references("Which code stores outstanding package deliveries?").empty(),
               "a simple name and description are distinct from a multi-column history table");
        expect(references("Where are claims held until sunset?").empty(),
               "a test in a Python multiline example cannot supply an asserted subject");
        const auto carriers = references("How do pets board in separate carriers?");
        expect(carriers.size() == 1 && carriers.contains("src/check.py"),
               "a Python assertion stays inside its named test");
        expect(references("Where are spare badges assigned to returning visitors?").contains("src/gate.cpp"),
               "project terminology preserves a full window of lexical descriptions");
    }
}

void vocabulary_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions.insert(f.options.profile.source_fact_extensions.end(), {".md", ".ts"});
    f.write("src/guide.md",
        "The station sends departing travelers a paper voucher\nusing `issueStub`.\n"
        "The apron signals an overdue transfer on the ramp with `ramp-late`.\n"
        "The retired method to cancel a reserved seat is `discardLegacy`.\n"
        "The agent hands out promotional samples using `choosePrize`.\n"
        "Travelers arrange rides to distant hotels\n\nSee `callDriver`.\n"
        "```text\nContainers arrive at southern gates using `moveGoods`.\n```\n");
    f.write("src/lobby.cpp", "void callDriver() { signal(); }\nvoid moveGoods() { dispatch(); }\n");
    f.write("src/run.cpp", "void issueStub();\nvoid run() { issueStub(); }\n");
    f.write("src/example.cpp", "// void issueStub() { print(); }\n");
    f.write("src/unrelated.cpp", "void issuestub() { print(); }\nvoid discardLegacy() { stop(); }\n");
    f.write("src/printer.cpp", "void issueStub() { print(); }\n");
    f.write("src/output.cpp", "void mark(Transfer& transfer) { transfer.flag(\"ramp-late\"); }\n");
    f.write("src/vendor1.cpp", "void choosePrize() { dispatch(); }\n");
    f.write("src/vendor2.cpp", "void choosePrize() { draw(); }\n");
    f.write("src/tests/journey.ts",
        "test('passengers recover a forgotten suitcase', () => { return restoreParcel(); });\n"
        "test('contact families about missing coats', () => { log(\"sendWord()\"); });\n");
    f.write("src/cloakroom.ts", "export const restoreParcel = () => inventory();\n");
    f.write("src/phone.ts", "export function sendWord() { ring(); }\n");
    f.write("src/desk.cpp", "// Parents reserve a carriage for infants\nvoid visit() { requestCart(); }\n");
    f.write("src/booking.cpp", "void requestCart() { push(); }\n");
    f.publish();
    const auto cache = f.base / "cache";
    const auto question = "Where are departing travelers sent a paper voucher?";
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    for (int pass = 0; pass != 2; ++pass) {
        SourceDiscoveryIndex reader(binding, cache);
        auto paths = [&](const std::string& q) {
            const auto result = reader.context_at_snapshot(binding, q);
            std::set<std::string> files;
            for (const auto& row : result.at("context").at("bodies"))
                if (row.at("role") == "selected") files.insert(row.at("path").get<std::string>());
            return files;
        };
        const auto found = paths(question);
        expect(found.contains("src/printer.cpp") && !found.contains("src/run.cpp") &&
               !found.contains("src/example.cpp") && !found.contains("src/unrelated.cpp"),
               "project prose finds an exact declaration, excluding comments, calls and different case");
        expect(paths("How does the apron signal overdue transfers on the ramp?").contains("src/output.cpp"),
               "a documented diagnostic requires the exact quoted key and a code anchor");
        expect(paths("Where can passengers recover a forgotten suitcase?").contains("src/cloakroom.ts"),
               "a test description leads to a separate arrow function");
        expect(paths("Where do parents reserve a carriage for infants?").contains("src/booking.cpp"),
               "a usage comment can identify the implementation behind a call");
        expect(!paths("How does the station contact families about missing coats?").contains("src/phone.ts"),
               "an example in a quoted string is not a call");
        expect(!paths("How does the station cancel a reserved seat?").contains("src/unrelated.cpp"),
               "retired documentation is not a vocabulary hint");
        expect(!paths("Where can travelers arrange rides to distant hotels?").contains("src/lobby.cpp") &&
               !paths("How do containers arrive at southern gates?").contains("src/lobby.cpp"),
               "documentation clues do not cross paragraphs or escape code fences");
        const auto ambiguous = paths("How does an agent hand out promotional samples?");
        expect(!ambiguous.contains("src/vendor1.cpp") && !ambiguous.contains("src/vendor2.cpp"),
               "do not guess between equally supported owners");
        expect(!paths("Where are departing travelers never sent a paper voucher?").contains("src/printer.cpp") &&
               !paths("Where are departing travelers sent a \"paper voucher\"?").contains("src/printer.cpp"),
               "negative requests and quoted phrases retain lexical semantics");
    }
    // A new generation changes the explanation while leaving the old
    // implementation in place. It must not inherit the earlier mapping.
    binding.generated_snapshot.reset();
    f.write("src/guide.md", "The station sends departing travelers a paper voucher using `stampCard`.\n");
    f.write("src/booth.cpp", "void stampCard() { print(); }\n");
    f.publish();
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    for (int pass = 0; pass != 2; ++pass) {
        SourceDiscoveryIndex next(binding, cache);
        const auto response = next.context_at_snapshot(binding, question);
        const auto& candidates = response.at("results").at(0).at("candidates");
        expect(std::any_of(candidates.begin(), candidates.end(), [](const Json& row) {
            return row.at("path") == "src/booth.cpp" && row.at("range_origin") == "referenced-definition";
        }) && std::none_of(candidates.begin(), candidates.end(), [](const Json& row) {
            return row.at("path") == "src/printer.cpp";
        }), "a changed guide and a restored reader use only the current snapshot");
        if (pass) expect(response.at("cache").at("status") == "restored", "new vocabulary is exercised on restore");
    }
    Fixture other(parent);
    other.write("src/printer.cpp", "void issueStub() { print(); }\n");
    other.publish();
    const auto plain = discover_source_candidates(other.options, {question});
    expect(plain.at("results")[0].at("candidates").empty(), "associations never cross project boundaries");
}

void automatic_freshness_checks(const fs::path& parent) {
    Fixture f(parent);
    auto& profile = f.options.profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    profile.source_fact_extensions.clear();
    profile.source_fact_max_files = 360;
    f.write(".gitignore", "excluded/\n");
    f.write("excluded/not-selected.md", "# Parking\n");
    f.write("docs/guide.md", "# Loading bay\n");
    f.write("src/empty", "");
    f.write("src/opaque", std::string("a\0b", 3));
    // Cross both selection batch limits. A second pass mixes entries
    // already classified on this thread with newly observed files.
    for (int i = 0; i < 285; ++i)
        f.write("src/part" + std::to_string(i), i == 279 ? std::string(530000, ' ') : "dock\n");
    f.publish();
    const auto verify = [&] { return assess_source_discovery_freshness(f.options); };
    const auto cold = std::async(std::launch::async, verify).get();
    expect(cold.current && cold.fully_verified && !cold.cache_hit && cold.source_count == 2,
           "cold discovery checks both eligible documents and all source bytes");
    prepare_freshness_cache(f.options);
    f.write("excluded/not-selected.md", "# Changed\n");
    expect(verify().current, "ignored changes are outside the selected inventory");
    const auto resized = f.options.root / "src/part283";
    const auto before = file_metadata(resized);
    f.write("src/part283", "longer\n");
    rejected([&] { (void)fingerprint_file(resized, before); }, "file-changed-during-verification");
    rejected([&] { (void)source_fingerprint_file(resized, "read-source-content", &before); },
             "file-changed-during-verification");
    f.write("src/part283", "dock\n");
    expect(verify().fully_verified, "an earlier size check cannot authorize a different file");
    const auto stamp = fs::last_write_time(f.options.root / "src/part284");
    f.write("src/part284", "deck\n");
    fs::last_write_time(f.options.root / "src/part284", stamp);
    expect(!verify().current, "same-size edit after a full batch cannot reuse the metadata cache");
    f.write("src/part284", "dock\n");
    f.write("docs/guide.md", "# Parking bay\n");
    const auto edited = verify();
    expect(!edited.current && edited.stale_sources >= 2, "a document is checked in both projections");
    f.write("docs/guide.md", "# Loading bay\n");
    f.write("src/opaque", "abc");
    expect(!verify().current, "binary to text changes the selected inventory");
    f.write("src/opaque", std::string("a\0b", 3));
    expect(verify().current, "restored inputs verify again");
    auto capped = profile;
    capped.source_fact_max_files = 3;
    f.write("a-new.md", "# Extra\n");
    const auto limited = ProjectFiles::scan(capped, f.options.root);
    expect(limited.sources.paths == std::vector<std::string>{"README.md", "a-new.md", "docs/guide.md"} &&
           limited.documents == limited.sources.paths && limited.sources.candidate_file_count == 289 &&
           limited.sources.capped_file_count == 286, "mixed cache hits and batched reads share the sorted cap");
    fs::remove(f.options.root / "a-new.md");
    f.write(".gitignore", "excluded/\nunused/\n");
    expect(!verify().current, "unchanged members do not mask an exclusion rule edit");
}

void packed_declaration_previews(const Profile& profile) {
    const std::vector<std::string> paths{"src/packed.js"};
    const auto secret = "sk-" + std::string(64, 'Q');
    const std::vector<std::string> lines{"class Alpha { run() {} } class Beta { run() {} }",
        "function after() {}", std::string(512, ' ') + secret};
    SyntaxFacts syntax;
    syntax.supported = syntax.complete = true;
    syntax.language = "ts";
    syntax.declarations = {{"run", "method", false, 1, 1, 1, 14}, {"run", "method", false, 1, 1, 1, 38},
                           {"combined", "function", false, 2, 1, 2, 49}, {"after", "function", false, 2, 2, 2, 57},
                           {"left", "method", false, 3, 3, 3, 63}, {"right", "method", false, 3, 3, 3, 66}};
    std::string language = "ts";
    std::vector<FactRow> rows;
    SourceRelationInputs relations;
    apply_syntax_source_facts(profile, paths.front(), syntax, lines, language, rows, relations, SourceMembership(paths));
    expect(rows.size() == 6 && rows[0].id != rows[1].id && rows[0].summary == lines[0] &&
           rows[1].summary == lines[0], "one shared header must preserve each declaration");
    expect(rows[2].summary == lines[0] + " " + lines[1] && rows[3].summary == lines[1],
           "a header must match both endpoints of the source range");
    expect(rows[4].summary == secret && rows[4].summary == rows[5].summary,
           "shared headers retain the complete literal");
}

void automatic_source_checks(const fs::path& parent) {
    Fixture f(parent);
    fs::remove(f.options.root / "README.md");
    auto& profile = f.options.profile;
    profile.root_files.clear();
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    profile.source_fact_extensions.clear();
    profile.source_fact_extractors = {"language", "retool"};
    packed_declaration_previews(profile);
    const std::string shell = "#!/bin/sh\nprintf 'Quillrotation\\n'\n";
    f.write("bin/rotate", shell);
    f.write("bin/.gitignore", "absent\n");
    f.write("infra/deploy.tf", "variable \"Cedarvolumes\" { type = string }\n");
    f.write("data/lookup.sql", "SELECT Marbleledger FROM reports;\n");
    f.write("src/packed.js", "class A { run() {} } class B { run() {} }\n");
    f.write("config/batch#one", "harvest_period = 12\n");
    f.write("config/batch-one", "startup_delay = 4\n");
    const std::string exclusions = "apps/desk/metadata.json\napps/desk/nested/lib/private.sql\nignored/\n";
    f.write(".shinignore", exclusions);
    f.write("apps/desk/metadata.json", "{}\n");
    f.write("apps/desk/nested/main.rsx", "<SqlQuery id=\"Report\" query={include(\"./lib/private.sql\")} />\n");
    f.write("apps/desk/nested/lib/private.sql", "SELECT Ignoredpayload FROM archive;\n");
    const auto secret = "sk-" + std::string(64, 'Q');
    f.write("config/isolated.custom", "EagerWitness\nShellquarantine " + secret + "\nEagerConclusion\n");
    f.write("ignored/second.custom", "Unselectedquarantine " + secret + "\n");
    f.write("binary.custom", std::string("Binarywitness\0xyz", 17));
    f.publish();

    const auto doctor = inspect_generated_kb_health(f.options, true);
    expect(doctor.counts.errors == 0 && doctor.counts.warnings == 0 && doctor.counts.documents == 0 &&
           doctor.counts.facts > 3, "automatic source-only doctor");
    const auto facts = read_file(f.options.out_root / kGeneratedDir / "facts.jsonl");
    const auto links = read_file(f.options.out_root / kGeneratedDir / "links.jsonl");
    expect(facts.find("app=apps/desk/nested") != std::string::npos &&
           facts.find("app=apps/desk ") == std::string::npos && facts.find("private.sql") == std::string::npos &&
           links.find("private.sql") == std::string::npos, "excluded Retool owners and payload bindings");

    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    RetrievalSession session(binding.generated_snapshot, false);
    SourceDiscoveryIndex reader(binding);
    // The stored configuration hash alone is not a selection binding.
    auto incompatible = binding;
    incompatible.profile.automatic_project_files = false;
    rejected([&] { reader.context_at_snapshot(incompatible, "Quillrotation"); },
             "source-discovery-binding-mismatch");
    rejected([&] { SourceDiscoveryIndex other(incompatible); }, "source-discovery-binding-mismatch");
    const auto found = reader.query_at_snapshot(binding, {"Quillrotation", "Cedarvolumes", "Marbleledger",
        "Ignoredpayload", "Unselectedquarantine", "Binarywitness", "Shellquarantine"});
    const auto& hits = found.at("results");
    expect(hits[0].at("candidates")[0].at("path") == "bin/rotate" &&
           hits[1].at("candidates")[0].at("path") == "infra/deploy.tf" &&
           hits[2].at("candidates")[0].at("path") == "data/lookup.sql", "automatic structural and extensionless inputs");
    for (std::size_t i = 3; i + 1 < hits.size(); ++i)
        expect(hits[i].at("candidates").empty(), "excluded and binary files must be absent");
    expect(hits.back().at("candidates").at(0).at("path") == "config/isolated.custom", "literal line missing");
    const auto projected = reader.context_at_snapshot(binding, "EagerWitness").at("context");
    expect(projected.at("bodies")[0].at("path") == "config/isolated.custom" &&
           projected.dump().find("EagerConclusion") != std::string::npos &&
           projected.dump().find(secret) != std::string::npos, "eager search keeps the full text");
    const auto& scope = found.at("source_scope");
    expect(scope.at("selection") == "automatic-project-text" && scope.at("roots") == Json::array({"."}) &&
           scope.at("extensions").empty() && scope.at("whole_project_coverage") == false, "effective automatic scope");
    const auto query = make_command_query_request(profile, {"Marbleledger"}, 4, 2);
    const auto brief = session.brief(query);
    expect(std::any_of(brief.at("facts").begin(), brief.at("facts").end(), [](const auto& row) {
        return row.at("path") == "data/lookup.sql" && row.at("record_type") == "source-text";
    }), "Brief returns real source-only lexical evidence");
    std::set<std::string> method_ids;
    for (const auto& row : session.inspect("src/packed.js").at("records").get<std::vector<Json>>())
        if (row.at("record_type") == "ts-method" && row.at("symbol_name") == "run" &&
            row.at("start_line") == 1 && row.at("end_line") == 1)
            method_ids.insert(row.at("id").get<std::string>());
    expect(method_ids.size() == 2, "same-line declarations retain distinct syntax identities");
    const auto inspected = session.inspect("bin/rotate");
    const auto& record = inspected.at("records")[0];
    expect(record.at("record_type") == "source-text" && !record.contains("symbol_name") &&
           record.at("range_origin") == "lexical", "extensionless source has a lexical record");
    const auto request = Json{{"schema_version", "shin.source-read-request.v1"}, {"snapshot_id", session.freshness().snapshot_id},
                              {"record_ids", Json::array({record.at("id")})}}.dump();
    const auto read = session.read_selected(request);
    expect(read.at("evidence").at("bodies")[0].at("text") == shell, "bounded snapshot read of extensionless source");
    const auto before_rule_edit = reader.context_at_snapshot(binding, "Quillrotation");
    const auto& info = before_rule_edit.at("index_freshness");
    expect(info.at("status") == "not-assessed" && info.at("current") == false &&
           info.at("fully_verified") == false && info.at("snapshot_id") == session.freshness().snapshot_id,
           "selected evidence does not certify the rest of a snapshot");
    const auto rule = f.options.root / "bin/.gitignore";
    const auto modified = fs::last_write_time(rule);
    reader.release_cached_pages();
    f.write("bin/.gitignore", "rotate\n");
    fs::last_write_time(rule, modified);
    rejected([&] { (void)session.manifest(); }, "project-exclusions-changed");
    rejected([&] { RetrievalSession reopened(binding.generated_snapshot, false); }, "project-exclusions-changed");
    rejected([&] { reader.context_at_snapshot(binding, "Quillrotation"); }, "project-exclusions-changed");
    rejected([&] { reader.selected_context_at_snapshot(binding, "Quillrotation"); }, "project-exclusions-changed");
    f.write("bin/.gitignore", "absent\n");
    expect(reader.context_at_snapshot(binding, "Quillrotation").at("context") == before_rule_edit.at("context"),
           "restored rules are reobserved on the same bound reader");
    f.write("config/.gitignore", "isolated.custom\n");
    rejected([&] { reader.context_at_snapshot(binding, "EagerWitness"); }, "project-exclusions-changed");
    fs::remove(f.options.root / "config/.gitignore");
    f.write(".shinignore", exclusions + "bin/rotate\n");
    rejected([&] { session.inspect("bin/rotate"); }, "project-exclusions-changed");
    rejected([&] { session.read_selected(request); }, "project-exclusions-changed");
    rejected([&] { session.brief(query); }, "project-exclusions-changed");
    rejected([&] { reader.query_at_snapshot(binding, {"Quillrotation"}); }, "project-exclusions-changed");
    rejected([&] { RetrievalSession stale(f.options, RetrievalSessionOpenMode::verified_snapshot); }, "project-exclusions-changed");

    Fixture empty(parent);
    fs::remove(empty.options.root / "README.md");
    empty.options.profile = profile;
    empty.write("unknown.data", std::string("\0\1\2", 3));
    empty.publish();
    const auto binary_only = inspect_generated_kb_health(empty.options, true);
    expect(binary_only.counts.errors > 0 && binary_only.counts.facts == 0 &&
           binary_only.counts.source_fact_candidate_files == 0, "a binary-only tree cannot qualify as searchable text");
    empty.write("changed.custom", "Initially selected text\n");
    const auto selected = enumerate_source_fact_paths(profile, empty.options.root);
    empty.write("changed.custom", std::string("\0\1\2", 3));
    rejected([&] { build_source_fact_rows(profile, empty.options.root, selected); }, "file-changed-during-verification");
}

void structure_source_checks(const fs::path& parent) {
    Fixture fixture(parent);
    auto& profile = fixture.options.profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    profile.source_fact_extensions.clear();
    fixture.write(".gitlab-ci.yml", "compile:\n  script: [echo compile]\ndeploy:\n  needs: [compile]\n  script: [echo deploy]\n");
    fixture.write(".buildkite/pipeline.yml", "steps:\n  - label: buildkiteWitness\n    command: echo ok\n");
    fixture.write(".env", "hiddenEnvironmentWitness=yes\n");
    fixture.write("edge/Chart.yaml", "apiVersion: v2\nname: edge\nversion: 0.1.0\n");
    fixture.write("edge/values.yaml", "rollout:\n  replicas: 3\n");
    fixture.write("edge/templates/_helpers.tpl", "{{ define \"edge.label\" }}edge{{ end }}\n");
    fixture.write("edge/templates/deploy.yaml", "name: {{ include \"edge.label\" . }}\nreplicas: {{ .Values.rollout.replicas }}\n"
        "{{ with .other }}{{ .Values.rollout.replicas }}{{ end }}\n");
    fixture.write("extra/Chart.yaml", "apiVersion: v2\nname: extra\nversion: 0.1.0\n");
    fixture.write("extra/values.yaml", "rollout:\n  replicas: 7\n");
    fixture.write("extra/templates/_helpers.tpl", "{{ define \"edge.label\" }}extra{{ end }}\n");
    fixture.write("infra/variables.tf", "variable \"region\" { type = string }\n");
    fixture.write("infra/selection.tf", "locals {\n  chosen = var.region\n  direct = instance.node\n"
        "  nested = local.hidden\n  loop = [for instance in [] : instance.node]\n}\n");
    fixture.write("infra/nested.tf", "resource \"instance\" \"node\" {\n  variable \"region\" { type = string }\n"
        "  locals { hidden = \"nested\" }\n}\n");
    fixture.write("infra/module/variables.tf", "variable \"region\" { type = string }\n");
    fixture.write("kube/config.yml", "apiVersion: v1\nkind: ConfigMap\nmetadata:\n  name: queue\n  namespace: fixtures\n");
    fixture.write("kube/other.yml", "apiVersion: v1\nkind: ConfigMap\nmetadata:\n  name: queue\n  namespace: elsewhere\n");
    fixture.write("kube/workload.yml", "apiVersion: apps/v1\nkind: Deployment\nmetadata:\n  name: demo\n  namespace: fixtures\nspec:\n"
        "  template:\n    spec:\n      containers:\n        - name: worker\n          envFrom:\n            - configMapRef:\n                name: queue\n");
    fixture.write("scripts/ops.py", "@instrument\nasync def schedule_reconcile():\n    return 2\n");
    fixture.write("Jenkinsfile", "pipeline {\n agent any\n stages { stage('Verify artifact') { steps { echo 'ok' } } }\n}\n");
    fixture.write("tools/Worker.cs", "public class Worker { public int CountJobs() => 1; }\n");
    fixture.write("ui/focus.css", ":focus-visible { outline: var(--review-ring); }\n");
    fixture.write("infra/edited.yaml", "unfinishedConfigWitness: [\n");
    fixture.publish();

    const auto graph = load_source_graph(fixture.options);
    const auto relation = [&](const char* source, const char* symbol, const char* target, int line) {
        return std::count_if(graph.links.begin(), graph.links.end(), [&](const auto& link) {
            return link.path == source && link.target == symbol && link.resolved_path == target &&
                   link.status == "resolved" && link.target_start_line == line &&
                   link.resolution.range_origin == "syntax-declaration";
        });
    };
    expect(relation(".gitlab-ci.yml", "compile", ".gitlab-ci.yml", 1) == 1, "GitLab YAML job dependency missing");
    expect(relation("edge/templates/deploy.yaml", "rollout.replicas", "edge/values.yaml", 2) == 1,
           "Helm value binding must stay in its chart and skip a rebound dot");
    expect(relation("edge/templates/deploy.yaml", "edge.label", "edge/templates/_helpers.tpl", 1) == 1,
           "Helm helper must resolve within the chart");
    expect(relation("infra/selection.tf", "var.region", "infra/variables.tf", 1) == 1,
           "Terraform reference must resolve to the module declaration despite nested and child module names");
    expect(relation("infra/selection.tf", "instance.node", "infra/nested.tf", 1) == 1,
           "Terraform loop variable must not create a link to a shadowed resource address");
    expect(relation("infra/selection.tf", "local.hidden", "infra/nested.tf", 3) == 0,
           "Nested HCL blocks must not define module locals");
    expect(relation("kube/workload.yml", "fixtures/queue", "kube/config.yml", 4) == 1,
           "Kubernetes ConfigMap link must honor its namespace");

    const auto facts = read_file(fixture.options.out_root / kGeneratedDir / "facts.jsonl");
    for (const auto* kind : {"python-function", "groovy-jenkins-stage", "csharp-method", "css-selector"})
        expect(facts.find(kind) != std::string::npos, "new language did not produce published syntax facts");
    expect(facts.find("yaml-key") == std::string::npos && facts.find("\"rollout.replicas\"") != std::string::npos,
           "Qualified YAML keys must be searchable without a fact row for every key");
    const auto found = discover_source_candidates(fixture.options, {
        "buildkiteWitness", "unfinishedConfigWitness", "hiddenEnvironmentWitness"
    });
    expect(found.at("results")[0].at("candidates")[0].at("path") == ".buildkite/pipeline.yml",
           "Buildkite pipeline must be selected");
    expect(found.at("results")[1].at("candidates")[0].at("range_origin") == "bounded-text-fallback",
           "unfinished config must remain searchable");
    expect(found.at("results")[2].at("candidates").empty(), "environment file must remain excluded");
}

void operation_checks(const fs::path& parent) {
    Fixture fixture(parent);
    fixture.options.profile.source_fact_extensions = {".rsx", ".java"};
    std::string widgets;
    for (int i = 0; i < 32; ++i)
        widgets += "<Text value={BudgetEditor.budgetChanges} label=\"BudgetEditor change template\" />\n";
    fixture.write("src/BudgetEditor/main.rsx", "<Frame>\n" + widgets +
        "<Event src=\"if (isValid) { await updateBudget.trigger(); }\" />\n</Frame>\n");
    fixture.write("src/BudgetEditor/actions.rsx", "<Frame>\n" + widgets +
        "<RESTQuery id=\"submitBudget\" method=\"post\" body={{ status: 'SENT_FOR_APPROVAL', changes: BudgetEditor.changes }} />\n</Frame>\n");

    std::string imports;
    for (int i = 0; i < 38; ++i)
        imports += "import sample.ShipmentBatchEventHandler" + std::to_string(i) + ";\n";
    fixture.write("src/ShipmentBatchRouter.java", "package sample;\n" + imports +
        "public class ShipmentBatchRouter {\n"
        "  void apply(Event event) {\n"
        "    if (event.is(ShipmentBatchOpenedEvent.class)) { handler.onShipmentBatchOpened(event.unpack(ShipmentBatchOpenedEvent.class)); }\n"
        "  }\n}\n");
    fixture.write("src/ShipmentBatchListener.java", "package sample;\n" + imports +
        "public class ShipmentBatchListener {\n"
        "  void onShipmentBatchOpened(ShipmentBatchOpenedEvent event) { service.onShipmentBatchOpened(event); }\n"
        "  void onShipmentBatchClosed(ExternalNotificationEvent event) { service.onShipmentBatchClosed(event); }\n"
        "}\n");
    fixture.publish();
    auto binding = fixture.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    SourceDiscoveryIndex reader(binding);
    const auto approval = reader.context_at_snapshot(binding,
        "Where does BudgetEditor decide how to save a budget change and what is submitted for approval?");
    const auto dispatch = reader.context_at_snapshot(binding,
        "Where does the transport consume shipment batch events, and which handler dispatches them?");
    const auto selected_text = [](const Json& context, const std::string& path, const std::string& witness) {
        const auto& bodies = context.at("context").at("bodies");
        return std::any_of(bodies.begin(), bodies.end(), [&](const Json& row) {
            return row.at("path") == path && row.at("role") == "selected" &&
                   row.at("text").get_ref<const std::string&>().find(witness) != std::string::npos;
        });
    };
    expect(selected_text(approval, "src/BudgetEditor/main.rsx", "updateBudget.trigger()") &&
           selected_text(approval, "src/BudgetEditor/actions.rsx", "SENT_FOR_APPROVAL"),
           "approval retrieval selects the mutation call and the submitted status");
    expect(selected_text(dispatch, "src/ShipmentBatchRouter.java", "handler.onShipmentBatchOpened(") &&
           selected_text(dispatch, "src/ShipmentBatchListener.java", "service.onShipmentBatchOpened("),
           "event dispatch retrieval selects the route and the listener implementation");
}

void java_local_budget_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("store/Store.java", "package store; public class Store { public void flush(){} }\n");
    f.write("Ticket.java", R"java(class Ticket {
    public boolean equals(Ticket t) { return true; }
    public boolean check(Object o) { return this.equals(o); }
    public boolean checkLocal(Ticket t) { return equals(t); }
    void wait(String value) {}
    void timed() throws Exception { wait(100L); }
})java");
    std::string bulk, repeated;
    for (int i = 0; i < 520; ++i) {
        bulk += "ping();\n";
        repeated += "ping(); ";
    }
    f.write("Job.java", "import store.Store;\nclass Job { Store store;\nprivate void ping() {}\nvoid bulk(){\n"
        + bulk + "}\nvoid persist() { store.flush(); }\n}\n");
    f.write("Small.java", "class Small {\n void ping() {}\n void run() { " + repeated + "}\n}\n");
    f.write("Field.ts", "export abstract class Base { protected read(){return 1} }\n"
        "export class Impl extends Base {\n save = () => super.read()\n"
        " delayed = () => { setTimeout(() => this.read(), 10) }\n}\n");
    IncrementalSources prior([](const std::string& data) { return fnv1a64(data); });
    (void)generate_outputs(f.options.profile, f.options.root, nullptr, &prior);
    f.write("Unrelated.java", "class Unrelated {}\n");
    IncrementalSources next([](const std::string& data) { return fnv1a64(data); });
    next.previous = std::move(prior.next);
    const auto updated = generate_outputs(f.options.profile, f.options.root, nullptr, &next);
    expect(next.reused() >= 5 && updated.files == generate_outputs(f.options.profile, f.options.root).files,
           "reused calls, owners and lexical bindings must match clean generation");
    f.publish();
    RetrievalSession session(GeneratedSnapshot::load(f.options), true);
    auto context = [&](const std::string& path, const std::string& symbol) {
        return session.inspect(path, symbol, "", {{"view", "context"}}).at("analysis");
    };
    const auto ticket = context("Ticket.java", "Ticket.equals");
    expect(ticket.at("direct_sites") == 1 && ticket.at("items").at(1).at("source_line") == 4 &&
           context("Ticket.java", "Ticket.wait").at("direct_sites") == 0,
           "an inherited Object overload must not bind to a same-arity declaration");
    expect(context("store/Store.java", "Store.flush").at("direct_sites") == 1 &&
           context("Job.java", "Job.persist").at("outgoing_sites") == 1,
           "local traffic must not displace external references or their owners");
    const auto distinct_lines = context("Job.java", "Job.ping");
    const auto repeated_line = context("Small.java", "Small.run");
    expect(distinct_lines.at("direct_sites") > 0 && distinct_lines.at("direct_sites") < 520 &&
           distinct_lines.at("gaps").dump().find("local-call-limit") != std::string::npos &&
           repeated_line.at("outgoing_sites") == 1 &&
           repeated_line.at("gaps").dump().find("local-call-limit") == std::string::npos,
           "local-call coverage must count distinct locations and report bounded observations");
    expect(context("Field.ts", "Impl.save").at("outgoing_sites") == 1 &&
           context("Field.ts", "Impl.delayed").at("outgoing_sites") == 0,
           "field arrow owns its call, not a nested anonymous callback");

    // Exceed the project budget independently of tree parsing or the file cap.
    std::vector<SourceRelationInputs> inputs(420);
    std::set<std::string> paths;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const auto path = "Api" + std::to_string(i) + ".java";
        paths.insert(path);
        auto& input = inputs[i];
        input.bindings.push_back({"member:java:Api", "emit", path, "", 1, 1, "syntax-declaration"});
        input.bindings.push_back({"member:java:Api", "run", path, "", 2, 490, "syntax-declaration"});
        for (int line = 3; line < 483; ++line) input.java_calls.push_back({1, 2, line});
    }
    const auto bounded = resolve_source_relations(inputs, paths);
    std::set<std::string> retained;
    for (const auto& link : bounded) retained.insert(link.path);
    expect(retained == paths && bounded.size() < 200000, "a large graph must preserve bounded coverage across files");
    for (std::size_t i = 1; i < inputs.size(); ++i) inputs[i].java_calls.resize(1);
    expect(resolve_source_relations(inputs, paths).size() == 480 + inputs.size() - 1,
           "unused per-file shares must be available to a larger class");
}

void receiver_boundary_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("helpers.ts", "export function createFixture() { return {}; }\n");
    f.write("reports.spec.ts", "import { createFixture } from './helpers';\n// " + std::string(970, 'z') +
        "\nexport function run() { return createFixture(); }\n");
    f.write("Dispatch.java", R"java(class Dispatch {
    void deliver() {
        run(() -> emit(1));
        this.emit(/* current */ 2);
        other.emit(3);
        emit();
        new Runnable() { public void run() { emit(4); } };
        class Inner { void other() { emit(5); } }
        repeat(1);
        spread(1);
    }
    private void emit(int value) {}
    private void repeat(int value) {}
    private void repeat(String value) {}
    private void spread(int... values) {}
}
class Derived extends Library {
    void emit(Object o) {}
    void entry() { emit("inherited string overload"); }
})java");
    f.write("base.ts", R"ts(export abstract class Writer {
    ['constructor']: typeof Writer
    protected flush() { return 1 }
    start() { return this.flush() }
    abstract finish(): void
})ts");
    f.write("module.ts", "export { Writer as Base } from './base'\n");
    f.write("target.ts", R"ts(import {Base} from './module'
export class Queue extends Base {
    publish = () => super.flush()
    save = () => { return this.flush() }
    bad = function() { return this.flush() }
    nested = { run() { return this.flush() } }
    finish() {}
}
class Hidden extends Base {
    ['flush'] = () => 7
    test() { return this.flush() }
}
class Unknown extends Base {
    [key] = other
    test() { return this.flush() }
}
)ts");
    f.publish();
    const auto graph = load_source_graph(f.options);
    std::set<std::pair<std::string, int>> sites;
    int deferred_sites = 0;
    for (const auto& edge : graph.links) {
        if (edge.status == "resolved" && edge.kind == "source-deferred-call") {
            expect(edge.path == "Dispatch.java" && edge.line == 3 && edge.source_symbol == "deliver" &&
                   edge.target == "emit" && edge.resolution.target_class == "Dispatch",
                   "the lambda must keep its lexical owner, separately from direct calls");
            ++deferred_sites;
        }
        if (edge.status != "resolved" || edge.kind != "source-call") continue;
        if (edge.path == "reports.spec.ts") {
            expect(edge.resolved_path == "helpers.ts" && edge.target == "createFixture",
                   "fixture helper binding changed");
            continue;
        } else if (edge.path == "Dispatch.java") {
            expect(edge.resolved_path == edge.path && edge.target == "emit" &&
                   edge.resolution.target_class == "Dispatch" && edge.target_start_line == 12 &&
                   edge.source_symbol == "deliver",
                   "a nested receiver, ambiguous overload or incompatible arity became a Java call");
        } else {
            expect(edge.resolved_path == "base.ts" && edge.resolution.target_class == "Writer" &&
                   edge.target == "flush" && edge.target_start_line == 3,
                   "incorrect abstract class member binding");
            if (edge.path == "target.ts")
                expect(edge.resolution.call == (edge.line == 3 ? CallResolution::super_call : CallResolution::inherited),
                       "field initializer lost its receiver kind");
        }
        sites.emplace(edge.path, edge.line);
    }
    expect(deferred_sites == 1 && sites == std::set<std::pair<std::string, int>>{{"Dispatch.java", 4},
           {"base.ts", 4}, {"target.ts", 3}, {"target.ts", 4}}, "member call sites or receiver safety changed");
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    SourceDiscoveryIndex reader(binding);
    const auto query = "Who calls the private emit method in Dispatch.java? Include same-file calls.";
    const auto result = reader.context_at_snapshot(binding, query);
    const auto& first = result.at("context").at("bodies").front();
    expect(first.at("range_origin") == "call-site-window" && first.at("start_line") <= 3 && first.at("end_line") >= 4,
           "named caller example lost the invocation");
    const auto inherited = reader.context_at_snapshot(binding,
        "Which methods call the inherited Writer.flush through super? Include target.ts and the base declaration.");
    const auto& bodies = inherited.at("context").at("bodies");
    expect(bodies.front().at("range_origin") == "call-site-window" &&
           std::any_of(bodies.begin(), bodies.end(), [](const Json& row) {
               return row.at("path") == "base.ts" && row.at("start_line") <= 3 && row.at("end_line") >= 3;
           }), "an explicit inherited call and its implementation should travel together");
    const auto negative = reader.context_at_snapshot(binding, "Who never calls emit in Dispatch.java?");
    expect(negative.dump().find("call-site-window") == std::string::npos,
           "a negative question cannot authorize a positive site refinement");
    expect(reader.selected_context_at_snapshot(binding, query).dump().find("call-site-window") == std::string::npos,
           "refresh selections cannot borrow graph examples");
    const auto test = reader.context_at_snapshot(binding,
        "Which browser tests call createFixture to prepare the Reports page?");
    const auto& example = test.at("context").at("bodies").front();
    expect(example.at("path") == "reports.spec.ts" && example.at("range_origin") == "call-site-window" &&
           example.at("end_line") == 3 && example.at("text").get<std::string>().find("return createFixture()") !=
               std::string::npos, "a test question needs the call, even on the last line, not just the import");
}

void http_wrapper_checks() {
    const auto imports = inspect_source_syntax(R"ts(import fetch from "./mock"
import {fetch as lookup} from "./dictionary"
import download from "node-fetch"
import {fetch as request} from "undici"
fetch("/local")
lookup("/not-a-route")
download("/download")
request("/items")
function test(download: Fn) { download("/shadow") }
)ts", "bindings.ts");
    std::vector<std::string> imported;
    for (const auto& decl : imports.declarations)
        if (decl.kind.starts_with("http-")) imported.push_back(decl.kind + " " + decl.name);
    expect(imports.complete && imported == std::vector<std::string>{"http-client GET /download", "http-client GET /items"},
           "direct HTTP classification must respect the imported module, symbol and scope");
    const auto facts = inspect_source_syntax(R"ts(import {getJson as load, sendText} from './http'
import {getJson as read} from './storage'
import type {postJson} from './http'
const prefix = '/books'
const dynamic = choose()
load<Item[]>(prefix + '/items')
sendText(prefix + '/items', 'PUT', body)
read(prefix + '/unrelated')
postJson('/types')
function shadow(prefix: string) { load(prefix + '/shadow') }
function other(load: Fn) { load('/wrong') }
load(dynamic + '/dynamic')
load(prefix + '/items/' + id)
sendText('/unknown', verb, body)
fetch(`${prefix}/detail`)
fetch(`${prefix}/detail/${id}`)
fetch(prefix + '/other')
)ts", "client.ts");
    std::vector<std::string> routes;
    for (const auto& decl : facts.declarations)
        if (decl.kind.starts_with("http-")) routes.push_back(decl.kind + " " + decl.name);
    expect(facts.complete && routes == std::vector<std::string>{"http-client-hint GET /books/items",
           "http-client-hint PUT /books/items", "http-client GET /books/detail", "http-client GET /books/other"},
           "HTTP hints must preserve literal routes and reject unknown or shadowed bindings");
}

void focused_contract_checks() {
    std::string schema = "openapi: 3.1.0\ncomponents:\n  schemas:\n";
    for (int i = 0; i < 600; ++i) schema += "    Item" + std::to_string(i) + ": {type: object}\n";
    schema += "paths:\n  /parcels:\n    get: {}\n    head: {}\n    options: {}\n";
    const auto ordinary = inspect_source_syntax(schema, "spec.yaml");
    const auto contract = inspect_contract_syntax(schema, "spec.yaml");
    expect(!ordinary.complete && !ordinary.error_nodes && contract.complete && contract.declarations.size() == 3 &&
           contract.declarations[0].name == "GET /parcels" && contract.declarations[0].line == 606 &&
           contract.declarations[1].name == "HEAD /parcels" && contract.declarations[2].name == "OPTIONS /parcels",
           "schema properties displaced actual operations or changed the normal indexing limit");
    expect(!inspect_contract_syntax(schema + "broken: [\n", "spec.yaml").complete,
           "a syntax error after the selected operation must invalidate inspection");
    std::string overflow = "openapi: 3.1.0\npaths:\n";
    for (int i = 0; i < 513; ++i) overflow += "  /item" + std::to_string(i) + ":\n    get: {}\n";
    expect(!inspect_contract_syntax(overflow, "spec.yaml").complete, "contract observation cap was bypassed");

    const std::string ddl =
        "CREATE TABLE depot.events (\n"
        "  id bigint GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY,\n"
        "  parcel_id int, owner_id int REFERENCES people.owners(id),\n"
        "  CONSTRAINT fk_events_parcel\n"
        "    FOREIGN KEY (parcel_id) REFERENCES depot.parcels(id)\n);\n";
    const auto tables = inspect_contract_syntax(ddl, "migration.sql");
    expect(tables.complete && tables.declarations.size() == 1 && tables.declarations.front().name == "depot.events" &&
           tables.declarations.front().line == 1 && tables.declarations.front().byte_offset == ddl.find("events"),
           "named keys or identity columns displaced a table contract");
    std::vector<std::pair<std::string, int>> refs;
    for (const auto& row : tables.relations)
        if (!row.definition) refs.emplace_back(row.name, row.line);
    expect(refs == std::vector<std::pair<std::string, int>>{{"people.owners", 3}, {"depot.parcels", 5}},
           "reference columns need separate, original source locations");
    for (const auto& invalid : {
            ddl + "CREATE TABLE broken (id int,\n",
            std::string(ddl).replace(ddl.find("BY DEFAULT"), 10, "BY INVALID"),
            std::string(ddl).replace(ddl.find("fk_events_parcel"), 16, "bad name"),
            std::string(ddl).replace(ddl.find("depot.parcels"), 13, "depot.")})
        expect(!inspect_contract_syntax(invalid, "migration.sql").complete,
               "a malformed constraint, column or unrelated statement escaped SQL verification");
    expect(inspect_contract_syntax("SELECT 'CONSTRAINT dummy FOREIGN KEY (id) REFERENCES hidden(id)';",
                                   "query.sql").relations.empty(), "SQL text is not a foreign key");

    const auto routes = [](std::string_view text, std::string_view path) {
        const auto facts = inspect_contract_syntax(text, path);
        expect(facts.complete, "valid scoped contracts should parse");
        std::vector<std::string> result;
        for (const auto& row : facts.declarations)
            if (row.kind.starts_with("http-")) result.push_back(row.kind + " " + row.name);
        return result;
    };
    const auto spring = routes(R"java(
        @RequestMapping(path="/parcels", produces=Media.JSON) class Store {
            @GetMapping(produces=Media.JSON) String list() { return ""; }
            @PostMapping void create() {}
            @PutMapping(path="/draft", consumes=Media.JSON) void edit() {}
            @DeleteMapping(path=PREFIX) void unknown() {}
            @GetMapping(value="/one", path="/two") void conflict() {}
            @Deprecated void unrelated() {}
            void noMapping() {}
        }
        @RequestMapping(BASE) class Unknown { @GetMapping void list() {} }
    )java", "Store.java");
    expect(spring == std::vector<std::string>{"http-handler GET /parcels", "http-handler POST /parcels",
           "http-handler PUT /parcels/draft"}, "method or class path was inferred from an unrelated annotation");
    const auto callers = routes(R"ts(
        import type { SignedRequest as Caller } from "./http";
        import type { OtherRequest } from "./unrelated";
        const prefix = "/parcels";
        function parcels(request: Caller) { return request(prefix, metadata); }
        function invoices(request: Caller) { return request("/invoices", metadata); }
        function shadow(request: Caller, prefix: string) { return request(prefix, metadata); }
        function wrong(request: OtherRequest) { return request("/wrong"); }
        function plain(request: Function) { return request("/plain"); }
        function nested(request: Caller) { return () => request("/nested"); }
        function local(request: Caller) { if (flag) { const request = other; return request("/local"); } }
        function changed(request: Caller) { return request(prefix + suffix); }
        fetch(prefix);
    )ts", "api-client.ts");
    expect(callers == std::vector<std::string>{"http-client-hint ? /parcels", "http-client-hint ? /invoices",
           "http-client GET /parcels"}, "only direct typed wrappers provide path hints, never inferred HTTP methods");
}

void literal_method_checks() {
    const auto facts = inspect_contract_syntax(R"ts(
        fetch("/one", {method: "POST", body: payload})
        fetch("/two", {"method": "PATCH"})
        fetch("/three", {method: "DELETE", ...other})
        fetch("/four", {method: method})
        fetch("/five", {method: "GET", method: "POST"})
        fetch("/six", {method: "POST", [key]: value})
        fetch("/seven", {method: "HEAD"})
        fetch("/eight", {method: "OPTIONS"})
    )ts", "service.ts");
    std::vector<std::string> seen;
    for (const auto& site : facts.declarations)
        if (site.kind == "http-client") seen.push_back(site.name);
    expect(seen == std::vector<std::string>{"POST /one", "PATCH /two", "? /three", "? /four", "? /five", "? /six",
                                            "HEAD /seven", "OPTIONS /eight"},
           "unknown overrides must not turn into known method contracts");
}

void java_mapping_markers() {
    const auto facts = inspect_source_syntax(R"java(
        @RequestMapping class Unspecified {
            @GetMapping public void list() {}
        }
        @RequestMapping("/books") class Books {
            @GetMapping public void all() {}
            @PostMapping() public void create() {}
            @DeleteMapping({"/x", "/y"}) public void remove() {}
            @GetMapping("/titles") public void titles() {}
        }
        @org.springframework.web.bind.annotation.RequestMapping("") class AtRoot {
            @GetMapping("/info") public void info() {}
        }
        @RequestMapping(path = "/categories") class Named {
            @GetMapping(value = "/all") public void categories() {}
        }
        @RequestMapping(PREFIX) class Dynamic {
            @GetMapping("/short") public void unknown() {}
        }
        class Other {
            @interface GetMapping { String value(); }
            @GetMapping("/local") public void local() {}
        }
    )java", "Controller.java");
    expect(facts.complete && facts.error_nodes == 0, "marker annotations are valid Java");
    std::vector<std::string> routes;
    for (const auto& decl : facts.declarations)
        if (decl.kind == "http-handler") routes.push_back(decl.name);
    expect(routes == std::vector<std::string>{"GET /books/titles", "GET /info", "GET /categories/all"},
           "only an explicit literal path establishes a route, even beside markers");
    for (const auto* name : {"list", "all", "create", "remove", "titles"})
        expect(std::any_of(facts.relations.begin(), facts.relations.end(), [name](const auto& edge) {
            return edge.domain == SyntaxRelationDomain::typed_member && edge.definition && edge.name == name;
        }), "an unknown route must preserve the Java member definition");
}

void graph_storage_checks(const fs::path& parent) {
    Fixture f(parent);
    const auto directory = f.options.out_root / kGeneratedDir;
    fs::create_directories(directory);
    {
        std::ofstream out(directory / "links.jsonl", std::ios::binary);
        for (int i = 0; i < 256; ++i) {
            const auto key = std::to_string(i);
            out << Json{{"path", "README.md"}, {"kind", "extension-" + key},
                        {"status", "detail-" + key}, {"text", "link description " + key},
                        {"target", "example"}, {"resolved_path", ""}, {"line", i + 1}}.dump() << '\n';
        }
        for (const auto* file : {"src/one.py", "src/two.py"}) {
            out << Json{{"path", file}, {"kind", "source-call"}, {"line", 12}, {"text", "place()"},
                        {"source_symbol", "dispatch"}, {"source_start_line", 10},
                        {"target", "place"}, {"resolved_path", "src/tools.py"}, {"status", "resolved"},
                        {"target_start_line", 1}, {"target_end_line", 2},
                        {"target_range_origin", "syntax-declaration"}}.dump() << '\n';
        }
        expect(out.good(), "write graph storage fixture");
    }
    SourceGraph moved;
    moved = load_source_graph(f.options);
    expect(moved.links.size() == 258 && moved.relation_labels.size() <= 64,
           "uncommon classifications cannot grow the shared dictionary indefinitely");
    for (std::size_t i = 0; i < 256; ++i) {
        const auto& row = moved.links[i];
        const auto key = std::to_string(i);
        expect(row.kind == "extension-" + key && row.status == "detail-" + key &&
               row.text == "link description " + key, "extra labels and descriptions survive growth and move");
        expect(row.source_symbol.empty() && &row.source_symbol == &moved.links.front().source_symbol,
               "empty owner names use a single graph-owned value");
    }
    const auto& left = moved.links.at(256);
    const auto& right = moved.links.at(257);
    expect(left.source_symbol == "dispatch" && &left.source_symbol == &right.source_symbol &&
           left.path != right.path && !moved.unique_call_owner("dispatch", left.path, 10) &&
           moved.incoming.at("src/tools.py").size() == 2, "sharing a spelling must not merge call owners");
}

void mixed_impact(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.options.profile.source_fact_extractors = {"language", "retool"};
    f.write("service/Store.java", "package db; public interface Store { void save(); void put(int x); void put(String s); }");
    f.write("service/Db.java", "package db; public class Db implements Store { public void save() {} }");
    f.write("service/Job.java", "package jobs; import db.Store; class Job { final Store store;\n"
        "void run() { store.save(); store.put(1); }\nvoid hidden(Object store) { store.save(); }\n"
        "void local() { Other store = create(); store.save(); } }\n");
    f.write("app/Routes.cs", "namespace Sample; partial class Routes { void Register() { Bind(); } }\n");
    f.write("app/Read.cs", "namespace Sample; partial class Routes {\n"
        "void Bind() { api.MapGet(\"/list\", List); }\nvoid List(Catalog c) { var rows = c.Rows; } }\n");
    f.write("app/Catalog.cs", "namespace Sample; class Catalog { public int Rows { get; set; } }");
    f.write("other/Routes.cs", "namespace Other; partial class Routes { void Bind() {} }");
    f.write("native/include/api.h", "int run_job(int x);\n");
    f.write("native/example/demo.c", "#include <api.h>\nint demo(void) {return run_job(3);}\n");
    f.write("native/src/abi.cpp", "#include \"api.h\"\nextern \"C\" int run_job(int x) {return x;}\n");
    f.write("native/unbound.c", "int unrelated(void) {return run_job(4);}\n");
    f.write("native/CMakeLists.txt", "add_subdirectory(src)\nadd_executable(example example/demo.c)\n"
        "target_link_libraries(example PRIVATE render)\n#target_link_libraries(example PRIVATE wrong)\n");
    f.write("native/src/CMakeLists.txt", "add_library(render STATIC abi.cpp)\n");
    f.write("project/pom.xml", "<project><groupId>dev</groupId><artifactId>parent</artifactId><version>1</version>"
        "<modules><module>api</module><module>app</module></modules></project>\n");
    const std::string common = "<project><parent><groupId>dev</groupId><artifactId>parent</artifactId><version>1</version></parent>\n";
    f.write("project/api/pom.xml", common + "<artifactId>api</artifactId></project>\n");
    f.write("project/app/pom.xml", common + "<artifactId>app</artifactId>\n<dependencies><dependency>"
        "<groupId>${project.groupId}</groupId><artifactId>api</artifactId><version>${project.version}</version></dependency>\n"
        "<dependency><groupId>dev</groupId><artifactId>api</artifactId><version>7</version></dependency>"
        "</dependencies></project>\n");
    f.write("gradle/settings.gradle.kts", "include(\":one\", \":two\")\n");
    f.write("gradle/build.gradle.kts", "project(\":one\") {\n dependencies { implementation(project(\":two\")) }\n}\n");
    f.write("apps/box/metadata.json", "{}\n");
    f.write("apps/box/main.rsx", "<App><RESTQuery id=\"StartAction\" /></App>\n");
    f.write("apps/box/lib/go.js", "const execute = (action) => action.trigger({});\nexecute(StartAction);\n"
        "const ignored = (action) => action;\nignored(StartAction);\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    const auto graph = reader_source_graph(binding);
    expect(reader_source_graph(binding) == graph, "immutable graph lifetime belongs to its snapshot");
    // Exercise a graph move and its private path ownership after destroying
    // the temporary graph. Neither direction may borrow the decoder's row.
    SourceGraph moved;
    moved = load_source_graph(f.options);
    expect(!moved.links.empty() && moved.links.size() == graph->links.size() &&
           moved.outgoing == graph->outgoing && moved.incoming == graph->incoming &&
           moved.resolution_issues == graph->resolution_issues && moved.named_callers == graph->named_callers,
           "resident and on-disk graph inventories must agree");
    // Independently rebuild the file lists from the decoded rows. Both
    // readers use the same builder, so comparing the two alone is insufficient.
    std::map<std::string, std::vector<std::uint32_t>> expected_in, expected_out;
    for (std::size_t i = 0; i < moved.links.size(); ++i) {
        const auto& link = moved.links[i];
        if (link.status != "ok" && link.status != "resolved") continue;
        expected_in[link.resolved_path].push_back(static_cast<std::uint32_t>(i));
        expected_out[link.path].push_back(static_cast<std::uint32_t>(i));
        if (link.kind != "source-call" && link.kind != "source-construct")
            expect(link.owner == GraphLink::absent && link.destination == GraphLink::absent,
                   "file positions must not become call vertices");
    }
    std::size_t used = 0;
    const auto check_groups = [&](const auto& groups, const auto& expected, bool incoming) {
        expect(groups.size() == expected.size(), "unexpected file groups");
        for (const auto& [key, ids] : groups) {
            expect(ids.begin() == moved.file_edges.data() + used && std::ranges::equal(ids, expected.at(key)),
                   "file grouping must preserve site order and multiplicity without holes");
            for (auto i : ids) {
                const auto& link = moved.links.at(i);
                expect(&(incoming ? link.resolved_path : link.path) == &key, "edge must borrow its own file key");
            }
            used += ids.size();
        }
    };
    check_groups(moved.incoming, expected_in, true);
    check_groups(moved.outgoing, expected_out, false);
    expect(used == moved.file_edges.size(), "graph retained unused adjacency slots");
    for (std::size_t i = 0; i < moved.links.size(); ++i) {
        const auto& disk = moved.links[i];
        const auto& memory = graph->links[i];
        for (const auto* label : {&disk.resolution.range_origin, &disk.resolution.reason, &disk.kind, &disk.status}) {
            const auto found = moved.relation_labels.find(*label);
            expect(found != moved.relation_labels.end() && &*found == label,
                   "a moved graph must own and share every declaration label");
        }
        for (const auto* label : {&memory.resolution.range_origin, &memory.resolution.reason,
                                  &memory.kind, &memory.status, &memory.text}) {
            const auto found = graph->relation_labels.find(*label);
            expect(found != graph->relation_labels.end() && &*found == label,
                   "resident edges must reuse the decoded classification labels");
        }
        expect(memory.path == disk.path && memory.resolved_path == disk.resolved_path && memory.text.empty() &&
               memory.kind == disk.kind && memory.line == disk.line && memory.status == disk.status &&
               memory.target == disk.target && memory.target_start_line == disk.target_start_line &&
               memory.target_end_line == disk.target_end_line && memory.resolution.range_origin == disk.resolution.range_origin &&
               memory.source_symbol == disk.source_symbol && memory.source_start_line == disk.source_start_line &&
               memory.resolution.reason == disk.resolution.reason, "resident graph lost a typed field");
    }
    auto edge = [&](std::string_view from, int line, std::string_view kind, std::string_view to) {
        return std::count_if(graph->links.begin(), graph->links.end(), [&](const GraphLink& row) {
            return row.path == from && (!line || row.line == line) && row.kind == kind &&
                   row.status == "resolved" && row.resolved_path == to;
        });
    };
    expect(edge("service/Job.java", 0, "source-call", "service/Store.java") == 1 &&
           edge("service/Job.java", 2, "source-call", "service/Store.java") == 1 &&
           edge("service/Db.java", 1, "source-implements", "service/Store.java") == 1,
           "Java typed fields, ambiguous overloads, shadowing and explicit interfaces");
    expect(edge("app/Routes.cs", 1, "source-call", "app/Read.cs") == 1 &&
           edge("app/Read.cs", 2, "source-handler", "app/Read.cs") == 1 &&
           edge("app/Read.cs", 3, "source-member", "app/Catalog.cs") == 1, "partial type and handler");
    expect(edge("native/example/demo.c", 1, "source-include", "native/include/api.h") == 1 &&
           edge("native/example/demo.c", 2, "source-call", "native/src/abi.cpp") == 1 &&
           edge("native/unbound.c", 0, "source-call", "native/src/abi.cpp") == 0, "local header and C ABI");
    expect(edge("native/CMakeLists.txt", 1, "source-module", "native/src/CMakeLists.txt") == 1 &&
           edge("native/CMakeLists.txt", 3, "source-dependency", "native/src/CMakeLists.txt") == 1,
           "CMake local target");
    expect(edge("project/pom.xml", 1, "source-module", "project/api/pom.xml") == 1 &&
           edge("project/app/pom.xml", 0, "source-dependency", "project/api/pom.xml") == 1,
           "Maven local module and versioned sibling dependency");
    expect(edge("gradle/build.gradle.kts", 1, "source-module", "gradle/settings.gradle.kts") == 1 &&
           edge("gradle/build.gradle.kts", 2, "source-reference", "gradle/settings.gradle.kts") == 1,
           "Gradle configuration and dependency are distinct");
    expect(edge("apps/box/lib/go.js", 2, "source-reference", "apps/box/main.rsx") == 1 &&
           !edge("apps/box/lib/go.js", 4, "source-reference", "apps/box/main.rsx"), "Retool trigger arguments");
    RetrievalSession session(binding.generated_snapshot, true);
    expect(session.inspect("app/Read.cs", "List").at("relations").at("total") == 1,
           "same-file handler selection");
    expect(session.inspect("service/Store.java", "Store").at("relations").at("total") == 1,
           "interface implementations are not class imports");
}

void script_resolution_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("pkg/package.json", R"({"name":"shared","exports":{".":{"types":"./index.ts","default":"./index.ts"}}})");
    f.write("app/package.json", R"({"dependencies":{"shared":"workspace:*"}})");
    f.write("pkg/index.ts", "export * from './api'\n");
    f.write("pkg/api.ts", "export function beforeGap() {}\n"
        "export const typed = factory.withTypes<number>?.()\nexport function afterGap() {}\n");
    f.write("app/use.ts", "import {beforeGap, typed, afterGap} from 'shared'\nbeforeGap(); typed(); afterGap();\n");
    f.write("lib/index.ts", "export function runAction<T>() {}\n");
    f.write("lib/use.ts", "import { runAction } from '.'\nasync function run() { await runAction<number>() }\n"
        "function other(){const runAction = () => 1; runAction()}\n");
    f.write("lib/nested/index.ts", "import {runAction} from '..'\nrunAction()\n");
    f.write("other.ts", "export function runAction() {}\n");
    f.write("nested/index/index.ts", "export function runAction() {}\n");
    f.write("nested/use.ts", "import {runAction} from '.'; runAction()\n");
    f.write("competing.ts", "export function runAction() {}\nexport {runAction} from './other'\n");
    f.write("competingUse.ts", "import {runAction} from './competing'; runAction()\n");
    f.write("invalid.ts", "export function runAction(\n");
    f.write("broken.ts", "export * from './lib'\nexport * from './invalid'\n");
    f.write("incomplete.ts", "export const spare = (helper.typed<number>?.())\nexport function runAction() {}\n");
    f.write("conflict.ts", "export * from './lib'\nexport * from './incomplete'\n");
    std::string fan = "export * from './lib'\n";
    for (int i = 0; i < 70; ++i) {
        const auto leaf = "leaf" + std::to_string(i);
        f.write(leaf + ".ts", "export function " + leaf + "(){}\n");
        fan += "export * from './" + leaf + "'\n";
    }
    f.write("wide.ts", fan);
    f.write("diamond.ts", "export * from './wide'\nexport * from './lib'\n");
    f.write("late.ts", fan + "export * from './other'\n");
    f.write("loop.ts", fan + "export * from './loop'\n");
    for (const std::string name : {"wide", "diamond", "late", "loop", "conflict", "broken"})
        f.write(name + "Use.ts", "import {runAction} from './" + name + "'\nrunAction()\n");
    f.publish();
    auto graph = load_source_graph(f.options);
    const auto count = [&](const std::string& path) {
        return std::count_if(graph.links.begin(), graph.links.end(), [&](const GraphLink& row) {
            return row.path == path && row.kind == "source-call" && row.status == "resolved";
        });
    };
    expect(count("app/use.ts") == 3, "equal package branches and independent declarations around a typed optional call");
    expect(count("lib/use.ts") == 1 && count("lib/nested/index.ts") == 1,
           "directory indexes and awaited typed call outside a shadowing block");
    expect(!count("nested/use.ts") && !count("competingUse.ts"), "no nested directory guess or conflicting named export");
    expect(count("wideUse.ts") == 1 && count("diamondUse.ts") == 1, "wide unambiguous star and diamond");
    expect(!count("lateUse.ts") && !count("loopUse.ts") && !count("conflictUse.ts") && !count("brokenUse.ts"),
           "a late conflicting export, cycle or incomplete competing branch cannot prove uniqueness");
    f.write("pkg/package.json", R"({"name":"shared","exports":{".":{"types":"./index.ts","default":"./api.ts"}}})");
    f.publish();
    graph = load_source_graph(f.options);
    expect(!count("app/use.ts"), "divergent conditional exports must not be guessed");
}

void script_partial_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("helpers.ts", "export function submit() {}\n");
    f.write("actions.ts",
        "import {submit as send} from './helpers';\n"
        "export function saveItem(){send()}\n"
        "export const typed = factory.withTypes<number>?.(saveItem(), send);\n"
        "function broken(){const t = factory.withTypes<number>?.(); saveItem(); send()}\n"
        "const other = factory.withTypes<number>?.(send()); export function applyNow(){saveItem()}\n"
        "function wire(){listen(send)}\n"
        "function shadow(send: any){send()}\n"
        "function skip(){broken()}\n");
    f.write("unsafe.ts", "import {submit} from './helpers';\nfunction ok(){submit()}\n"
        "const t = factory.withTypes<number>?.();\nexport function unfinished(\n");
    f.write("duplicate.ts", "import {submit} from './helpers';\nfunction run(){submit()}\n"
        "const submit = factory.withTypes<number>?.();\n");
    f.publish();
    const auto graph = load_source_graph(f.options);
    std::multiset<std::tuple<std::string, std::string, std::string, std::string, int>> sites;
    for (const auto& row : graph.links) {
        if (row.kind != "source-call" && row.kind != "source-callback") continue;
        expect(row.status == "resolved" && row.path == "actions.ts", "unexpected partial-module site");
        sites.emplace(row.source_symbol, row.kind, row.resolved_path, row.target, row.line);
    }
    expect(sites == decltype(sites){
        {"saveItem", "source-call", "helpers.ts", "submit", 2},
        {"applyNow", "source-call", "actions.ts", "saveItem", 5},
        {"wire", "source-callback", "helpers.ts", "submit", 6}},
        "only independent bindings, calls and callbacks survive a known optional generic gap");
    std::ifstream facts(f.options.out_root / kGeneratedDir / "facts.jsonl");
    std::set<std::string> incomplete;
    for (std::string line; std::getline(facts, line);) {
        const auto fact = Json::parse(line);
        if (fact.at("record_type") == "ts-syntax-incomplete") incomplete.insert(fact.at("path").get<std::string>());
    }
    expect(incomplete == std::set<std::string>{"actions.ts", "duplicate.ts", "unsafe.ts"},
           "recovery preserves each incomplete syntax marker");
}

void script_receiver_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("types.ts",
        "export class East {\n"
        "  pay() { return 1; }\n"
        "  run() { return this.pay(); }\n"
        "  static batch() { return 3; }\n"
        "  bind() { return () => this.pay(); }\n"
        "  bad() { return function() { return this.pay() }; }\n"
        "}\n"
        "export class West {\n"
        "  pay() { return 2; }\n"
        "  static pay() { return 33; }\n"
        "}\nexport function pay() {}\n");
    f.write("barrel.ts", "export { East as Main, West } from './types';\n");
    f.write("use.ts",
        "import { Main as A, West } from './barrel';\n"
        "import * as pkg from './types';\n"
        "import type { East as E } from './types';\n"
        "const client = new A();\n"
        "client.pay();\n"
        "client.batch();\n"
        "A.batch();\n"
        "A.pay();\n"
        "new A().pay();\n"
        "new pkg.East().pay();\n"
        "const w = new West();\n"
        "w.pay();\n"
        "West.pay();\n"
        "function release(c: A) { c.pay() }\n"
        "function tryRelease(c?: E) { c?.pay() }\n"
        "function wrong(client: unknown) { client.pay() }\n"
        "function block(){ const client = new West(); client.pay() }\n"
        "function factory(){ const client = make(); client.pay() }\n"
        "function typedFactory(){ const client: A = make(); client.pay() }\n"
        "function branch(){ let copy = new A(); copy = new West(); copy.pay() }\n"
        "function props(client: A|West){client.pay()}\n"
        "function generic<A>(c: A) {c.pay()}\n"
        "function inner(A: any){ const obj = new A(); obj.pay() }\n"
        "function late() {let later: A; setup(()=>later = new A()); test(()=>later.pay())}\n"
        "function nope(){ const c = new A(); c.pay = () => 3; c.pay() }\n"
        "function direct(){ return client.run() }\n"
        "client['pay'](); client.unknown();\n"
        "const text = 'client.pay()'; const ref = client.pay;\n");
    f.write("fallback.js", "export default class Order {\n submit() { return true }\n}\n");
    f.write("fallback-user.js", "import Ticket from './fallback'; new Ticket().submit()\n");
    f.write("left.ts", "export class Ledger { save() {} }\n");
    f.write("right.ts", "export class Ledger { save() {} }\n");
    f.write("mix.ts", "export * from './left'; export * from './right';\n");
    f.write("conflict.ts", "import { Ledger } from './mix'; new Ledger().save();\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    RetrievalSession session(binding.generated_snapshot, true);
    const auto graph = reader_source_graph(binding);
    std::map<int, std::pair<std::string, int>> calls;
    for (const auto& edge : graph->links) {
        if (edge.path != "use.ts" || edge.resolution.target_class.empty()) continue;
        expect(edge.kind == "source-call" && edge.resolved_path == "types.ts", "method call binding");
        expect(calls.emplace(edge.line, std::make_pair(edge.resolution.target_class, edge.target_start_line)).second,
               "one resolved target at each unambiguous use");
    }
    expect(calls == std::map<int, std::pair<std::string, int>>{
        {5, {"East", 2}}, {7, {"East", 4}}, {9, {"East", 2}}, {10, {"East", 2}},
        {12, {"West", 9}}, {13, {"West", 10}}, {14, {"East", 2}}, {15, {"East", 2}},
        {17, {"West", 9}}, {24, {"East", 2}}, {26, {"East", 3}}},
        "explicit constructor/type proof, lexical shadows, overrides and delayed setup");
    const auto inspect = [&](const std::string& file, const std::string& name) {
        return session.inspect(file, name).at("relation_page").at("total").get<int>();
    };
    expect(inspect("fallback.js", "submit") == 1 && inspect("left.ts", "save") == 0 &&
           inspect("right.ts", "save") == 0, "JS default class and ambiguous TS star");
    const auto context = session.inspect("types.ts", "pay", "", {{"view", "context"}, {"line", 2}}).at("analysis");
    expect(context.at("direct_sites") == 8 && context.at("items")[0].at("text").get<std::string>().find("return 1") !=
           std::string::npos, "method inspection is scoped to a single definition");
    const auto named = session.inspect("types.ts", "East.pay", "", {{"view", "context"}}).at("analysis");
    expect(named.at("items") == context.at("items") && named.at("items")[0].at("qualified_name") == "East.pay",
           "class selector and exact line agree");
    expect(session.inspect("types.ts", "Other.pay", "", {{"view", "context"}}).at("analysis").at("items").empty(),
           "qualified method never falls back to a different class");
    const auto changed = session.inspect("types.ts", "", "", {{"view", "impact"},
        {"changes", Json::array({Json{{"start_line", 2}, {"end_line", 2}}})}}).at("analysis");
    expect(changed.at("direct_sites") == 8 && changed.at("declarations") == 1, "no class-wide impact");
    const auto& chain = changed.at("items").back();
    expect(chain.at("role") == "indirect" &&
           chain.at("chains").at("examples")[0][1].at("symbol") == "direct", "exact method owner in named chains");
    SourceDiscoveryIndex index(binding);
    const auto query = [&](const std::string& question) {
        return index.context_at_snapshot(binding, question).at("context").at("bodies");
    };
    for (const auto* question : {"Who calls East.pay?", "Who calls `East.pay` in types.ts?"})
        expect(query(question)[0].at("call_sites") == 8, question);
    for (const auto* question : {"Who calls pay?", "Who calls Other.pay?", "Who calls West.pay?",
                                 "Who does not call East.pay?", "Who calls East.pay or West.pay?"})
        expect(query(question).dump().find("\"call_sites\"") == std::string::npos, question);
}

void script_usage_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("core.tsx",
        "export const commitItem = () => 42;\n"
        "const action = () => commitItem();\n"
        "export const Panel = () => <button onClick={commitItem}>{action()}</button>;\n"
        "export function Page() {return <Panel/>}\n"
        "export function sibling() {}\n"
        "export class Batch {}\n"
        "const local = require('./dep'); local();\n"
        "const text = 'unused'; consume(text);\n"
        "function shadow(commitItem: any) {commitItem()}\n"
        "function loop(){ for(const [commitItem] of items) commitItem(); }\n"
        "function install(){queue(() => commitItem())}\n"
        "export function recursive(){ recursive() }\n");
    f.write("use.tsx",
        "import {sibling, commitItem as save, Batch} from './core';\n"
        "import * as actions from './core';\n"
        "export function Other(){sibling()}\n"
        "export function wire(){[1].map(save); submit(actions.commitItem);}\n"
        "export const Print = () => <button onClick={save}/>;\n"
        "export const start = () => new Batch();\n"
        "export const render = () => <actions.Page/>;\n");
    f.write("twin.ts", "export function twice() {}\nfunction one(){twice()} function two(){twice()}\n");
    f.write("tile.tsx", "export function TileButton(){return <button/>}\nconst Local = () => <TileButton/>;\n");
    f.write("tile-user.tsx", "import {TileButton} from './tile';\nconst External = () => <TileButton/>;\n");
    f.write("indirect.ts", "import {wire, Other} from './use';\nexport function via(){wire(); Other()}\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    RetrievalSession session(binding.generated_snapshot, true);
    const auto report = session.inspect("core.tsx", "commitItem");
    const auto& page = report.at("relation_page");
    const auto& impact = page.at("impact");
    expect(page.at("total") == 5 && impact.at("call_sites") == 2 && impact.at("same_file_sites") == 3 &&
           impact.at("callback_arguments") == 1 && impact.at("jsx_function_props") == 2,
           "callback lines and local calls are distinct, parameters and loop bindings are excluded");
    const auto& chains = impact.at("chains");
    expect(chains.at("distinct_owners_by_hop") == Json::array({1, 1, 1}) &&
           chains.at("examples").size() == 2 && !chains.at("budget_exhausted").get<bool>() &&
           chains.at("examples")[1][0].at("symbol") == "action" &&
           chains.at("examples")[1][1].at("symbol") == "Panel" &&
           chains.at("examples")[1][2].at("symbol") == "Page" &&
           chains.at("examples")[1][2].at("kind") == "source-jsx",
           "chains join by owner, never by a sibling, function reference or nested callback");
    expect(session.inspect("core.tsx", "Batch").at("relation_page").at("impact").at("constructor_sites") == 1,
           "constructor invocation is distinct");
    expect(session.inspect("core.tsx", "recursive").at("relation_page").at("impact").at("chains")
               .at("distinct_owners_by_hop") == Json::array({0, 0, 0}), "recursion is not an indirect caller");
    expect(session.inspect("core.tsx", "local").at("relations").at("total") == 0 &&
           session.inspect("core.tsx", "text").at("relations").at("total") == 0,
           "CommonJS aliases and literal arguments are not local functions");
    const auto callers = session.inspect("core.tsx", "Panel").at("relation_page").at("impact");
    expect(callers.at("jsx_sites") == 1 && callers.at("chains").at("examples")[0][1].at("symbol") == "render",
           "JSX chain crosses a namespace import");
    std::size_t work = 1;
    const auto limited = symbol_chains(*reader_source_graph(binding), "core.tsx", "commitItem", 3, work);
    expect(limited.at("budget_exhausted") == true && work == 0, "bounded traversal is explicit");
    work = 3;
    const auto exact = symbol_chains(*reader_source_graph(binding), "core.tsx", "commitItem", 3, work);
    expect(!exact.at("budget_exhausted").get<bool>() && exact.at("edges_examined") == 3 &&
           exact.at("distinct_owners_by_hop") == Json::array({1, 1, 1}),
           "unrelated symbols and callback arguments consume no caller traversal budget");
    SourceDiscoveryIndex index(binding);
    for (auto question : {"Where is commitItem passed as a callback?", "Which handlers receive commitItem as an argument?"}) {
        const auto context = index.context_at_snapshot(binding, question);
        const auto& bodies = context.at("context").at("bodies");
        expect(bodies.at(0).at("function_value_sites") == 3 && bodies.at(0).at("function_value_files") == 2 &&
               !bodies.at(0).contains("call_sites"), "value usage is a separate query result");
    }
    const auto answer = index.context_at_snapshot(binding, "Who calls commitItem?");
    expect(answer.at("context").at("bodies")[0].at("call_sites") == 2,
           "named query includes local calls without counting value references");
    const auto twin = index.context_at_snapshot(binding, "Who calls twice?");
    expect(twin.at("context").at("bodies")[0].at("call_sites") == 1 &&
           session.inspect("twin.ts", "twice").at("relation_page").at("impact").at("chains")
               .at("distinct_owners_by_hop")[0] == 2, "same line retains both lexical owners");
    for (const auto* question : {"How is the response sent twice to a caller?",
                                 "Which callers can retry twice on failure?",
                                 "What happens when commitItem reports a failure to the caller?"}) {
        const auto reply = index.context_at_snapshot(binding, question);
        const auto& context = reply.at("context");
        expect(!context.at("bodies").empty() &&
               std::none_of(context.at("bodies").begin(), context.at("bodies").end(),
                            [](const Json& row) { return row.contains("call_sites"); }) &&
               std::none_of(context.at("relations").begin(), context.at("relations").end(),
                            [](const Json& row) { return row.at("direction") == "incoming"; }),
               "a caller receiving a result cannot turn an ordinary word into a call target");
    }
    const auto explicit_owner = index.context_at_snapshot(binding, "Who is the caller of twice?");
    expect(explicit_owner.at("context").at("bodies")[0].at("call_sites") == 1,
           "an explicit lower-case call target still resolves");
    const auto shared = index.context_at_snapshot(binding, "Which shared UI button components are used?");
    const auto& bodies = shared.at("context").at("bodies");
    expect(bodies[0].at("jsx_reference_sites") == 1 &&
           std::none_of(bodies.begin(), bodies.end(), [](const auto& body) {
               return body.value("relation_kind", "") == "source-jsx" && body.at("path") == "tile.tsx";
           }), "broad component totals and examples exclude internal uses");
    expect(index.context_at_snapshot(binding, "Where is TileButton used?").at("context").at("bodies")[0]
               .at("jsx_reference_sites") == 2, "named JSX query includes internal uses");
    for (const auto* question : {"Which views cannot render TileButton?",
                                 "Which UI components cannot use TileButton?",
                                 "Who calls commitItem and renders TileButton?"}) {
        const auto answer = index.context_at_snapshot(binding, question).at("context");
        expect(!answer.at("bodies").empty() && std::none_of(answer.at("bodies").begin(), answer.at("bodies").end(),
               [](const Json& row) {
                   return row.contains("jsx_reference_sites") || row.contains("call_sites") ||
                          row.value("relation_kind", "") == "source-jsx";
               }), question);
    }
    const auto missing = index.context_at_snapshot(binding, "Where is TileButton passed as a callback?");
    expect(!missing.at("context").at("bodies").at(0).contains("jsx_reference_sites") &&
           !missing.at("context").at("bodies").at(0).contains("function_value_sites"),
           "a rendered component alone does not answer a function-value question");
    expect(index.selected_context_at_snapshot(binding, "commitItem callback").dump().find("function_value_sites") ==
           std::string::npos, "no callback inference from selected-only context");
}

void script_dispatch_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("base.ts", R"ts(export class Root {
  send() { return 1; }
  ping() { return 1; }
  static stat() { return 1; }
  get level(){ return 1; }
}
export class Mid extends Root {
  send(){ return super.send()+1; }
}
export class Shield extends Root {
  get send(){return () => 1;}
  ping = () => 2
}
export class Wrapped extends Root {
 constructor() {super(); this.send = this.send.bind(this)}
}
)ts");
    f.write("api.ts", R"ts(import { Mid as Parent, Root } from './base'
export class Leaf extends Parent {
 refresh(){this.send(); this.ping(); }
 static create(){return new Leaf()}
 static bar(){return super.stat()}
}
export function make() { return new Leaf() }
export const build = () => new Leaf()
export const rest = () => new Root()
export function mixed(x: boolean){if(x)return new Leaf(); return new Root()}
export async function later(){return new Leaf()}
)ts");
    f.write("lib.ts", R"ts(export { Leaf as Child, make as acquire, build, mixed, later } from './api'
)ts");
    f.write("calls.ts", R"ts(import {Child, acquire, build, mixed, later} from './lib'
import {Shield, Wrapped, Root} from './base'
new Child().send()
new Child().ping()
Child.stat()
const c = acquire()
c.send()
acquire().ping()
build().send()
Child.create().send()
const byStatic = Child.create()
byStatic.ping()
mixed().ping()
later().ping()
new Shield().send()
new Shield().ping()
new Wrapped().send()
function substitute(){}
const r = new Root()
r.send = substitute
r.send()
r.ping()
const x = new Child()
Object.defineProperty(x, 'send', {value: substitute})
x.send()
x.ping()
const y = new Root()
const z = y
z.send = substitute
y.send()
)ts");
    f.write("unsafe.ts", R"ts(import { Root as R } from './base'
export class Writes {
  pay(){return 1}
}
export class Factory {
  static make(){return new R()}
}
const shadow = new R()
const alias = shadow
Reflect.set(alias, 'send', () => 0)
shadow.send()
const a = new R()
if (flag) a.ping = custom
a.ping()
const b = new R()
delete b.send
b.send()
const d = new R()
d[dynamic] = custom
d.send()
const f = Factory.make()
f.send()
const branch = new R()
if(flag) { branch.ping = custom; }
branch.ping()
const x = new R()
x.send = custom
if(flag) x.send()
function custom(){}
export class A extends B {one(){}}
export class B extends A {two(){}}
new A().one()
new A().two()
class A2 extends R{ send() {super.send()} }
new A2().send()
class Rebound extends R {send() { return 1 }}
Rebound.prototype.send = custom
new Rebound().send()
const g = new R()
Object.assign(g, {color: 1})
g.send()
class Accessor extends R { set send(v) {} }
const setter = new Accessor()
setter.send = custom
setter.send()
const unknown = new Unknown()
unknown.send = custom
unknown.send()
class Redirect extends R {constructor(){super(); return new Accessor()}}
new Redirect().ping()
const blocked = new R()
Object.assign(blocked, {send: custom})
blocked.send()
blocked.ping()
const changed = new R()
Object.defineProperties(changed, {ping: {value: custom}})
changed.send()
changed.ping()
function hidden(R: any){ return new R() }
hidden(null).ping()
)ts");
    f.write("confidence.js", R"js(class Base {
 send(){return "base"}
}
class Fields extends Base { send = () => 1 }
class Sub extends Fields {send(){return "sub"}}
new Sub().send()
class Construct extends Base {constructor(){super();this.send = other}}
class Inherit extends Construct {send(){return "inherited"}}
new Inherit().send()
class Works extends Base {send(){return "child"}}
const p = Works.prototype
p.send = other
new Works().send()
class Prototype extends Base {send(){return "prototype"}}
Prototype["prototype"].send = other
new Prototype().send()
class Maybe extends Base {}
const value = new Maybe()
let alias
alias = value
alias.send = other
value.send()
class Repaired extends Base {run(){return super.send()}}
Object.setPrototypeOf(Repaired.prototype, Other.prototype)
new Repaired().send()
const fresh = new Base()
fresh.other = 3
fresh.send()
)js");
    std::string fluent = "import {check} from 'external';\nimport {Root} from './base';\n";
    for (int i = 0; i < 540; ++i) fluent += "check(1).matches(1);\n";
    f.write("suite.ts", fluent + "new Root().ping();\n");
    f.publish();
    const auto graph = load_source_graph(f.options);
    using Route = CallResolution;
    using Site = std::tuple<int, std::string, std::string, int, Route>;
    std::map<std::string, std::set<Site>> calls;
    for (const auto& edge : graph.links) {
        if (edge.resolution.target_class.empty() && edge.resolution.call == Route::direct) continue;
        expect(edge.kind == "source-call" && edge.status == "resolved", "only resolved calls have provenance");
        expect(calls[edge.path].emplace(edge.line, edge.resolution.target_class, edge.target,
                                         edge.target_start_line, edge.resolution.call).second,
               "one dispatch record per source and implementation");
    }
    expect(calls["base.ts"] == std::set<Site>{{8, "Root", "send", 2, Route::super_call}} &&
           calls["api.ts"] == std::set<Site>{{3, "Mid", "send", 8, Route::inherited},
               {3, "Root", "ping", 3, Route::inherited}, {5, "Root", "stat", 4, Route::super_call}},
           "nearest instance and static ancestors across aliased imports");
    expect(calls["calls.ts"] == std::set<Site>{
        {3, "Mid", "send", 8, Route::inherited}, {4, "Root", "ping", 3, Route::inherited},
        {5, "Root", "stat", 4, Route::inherited}, {7, "Mid", "send", 8, Route::factory_inherited},
        {8, "Root", "ping", 3, Route::factory_inherited}, {9, "Mid", "send", 8, Route::factory_inherited},
        {10, "Leaf", "create", 4, Route::direct}, {10, "Mid", "send", 8, Route::factory_inherited},
        {11, "Leaf", "create", 4, Route::direct}, {12, "Root", "ping", 3, Route::factory_inherited},
        {17, "Root", "send", 2, Route::inherited}, {21, "", "substitute", 18, Route::assigned},
        {22, "Root", "ping", 3, Route::direct}, {26, "Root", "ping", 3, Route::inherited}},
        "factory routes, fields, getters, self-binding and named replacement without an old receiver edge");
    expect(calls["unsafe.ts"] == std::set<Site>{
        {21, "Factory", "make", 6, Route::direct}, {22, "Root", "send", 2, Route::factory},
        {34, "Root", "send", 2, Route::super_call}, {35, "A2", "send", 34, Route::direct},
        {41, "Root", "send", 2, Route::direct}, {54, "Root", "ping", 3, Route::direct},
        {57, "Root", "send", 2, Route::direct}},
        "cycles, setters, alias mutation, shadowing and computed writes must not invent a target");
    expect(calls["confidence.js"] == std::set<Site>{{28, "Base", "send", 2, Route::direct}},
           "own instance slots beat subclass methods and prototype aliases invalidate lookup");
    expect(calls["suite.ts"] == std::set<Site>{{543, "Root", "ping", 3, Route::direct}},
           "unproved fluent calls must not crowd out concrete receivers");
}

void script_reuse_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("leaf.ts", "export function submit() {}\n");
    f.write("barrel.ts", "export * from './leaf'\n");
    f.write("tsconfig.json", R"({"compilerOptions":{"paths":{"lib":["./barrel"]}}})");
    f.write("caller.ts", "import {submit} from 'lib';\nfunction own(){submit(); register(submit)}\nexport function view(){own()}\n");
    IncrementalSources::Files previous;
    auto refresh = [&]() {
        IncrementalSources delta([](const std::string& data) { return fnv1a64(data); });
        const bool updated = !previous.empty();
        delta.previous = std::move(previous);
        auto fast = generate_outputs(f.options.profile, f.options.root, nullptr, &delta);
        auto clean = generate_outputs(f.options.profile, f.options.root);
        expect(fast.files == clean.files, "incremental script binding differs from clean generation");
        if (updated) expect(delta.reused() >= 2, "unchanged caller syntax must be reused");
        previous = std::move(delta.next);
        f.publish();
        return load_source_graph(f.options);
    };
    auto count = [](const SourceGraph& graph) {
        return std::count_if(graph.links.begin(), graph.links.end(), [](const GraphLink& edge) {
            return edge.status == "resolved" && edge.target == "submit" && edge.path == "caller.ts";
        });
    };
    expect(count(refresh()) == 2, "function used as call and value");
    f.write("leaf.ts", "export const submit = factory()\n");
    expect(count(refresh()) == 1, "rebinding removes a callback without a function declaration");
    f.write("alt.ts", "export function submit() {}\n");
    f.write("barrel.ts", "export * from './leaf'\nexport * from './alt'\n");
    auto graph = refresh();
    expect(!count(graph) && graph.resolution_issues.at("caller.ts").contains("ambiguous-export"),
           "competing export removes the old binding");
    f.write("alt.ts", "export function submit(\n");
    graph = refresh();
    expect(!count(graph) && graph.resolution_issues.at("caller.ts").contains("partial-module"),
           "a partial competing export cannot silently prove uniqueness on refresh");
    f.write("alt.ts", "export function submit() {}\n");
    f.write("tsconfig.json", R"({"compilerOptions":{"paths":{"lib":["./alt"]}}})");
    expect(count(refresh()) == 2, "new alias resolves a prior conflict without reparsing the caller");
    f.write("caller.ts", "import {submit} from 'lib';\nconst t = factory.withTypes<number>?.(submit());\n"
        "function own(){submit(); register(submit)}\n");
    expect(count(refresh()) == 2, "an isolated grammar gap preserves independent sites on refresh");
    f.write("alt.ts", "export const submit = factory()\n");
    expect(count(refresh()) == 1, "reuse partial syntax but recheck callback targets");
    f.write("caller.ts", "import {submit} from 'lib';\nfunction own(){submit()}\nexport function unfinished(\n");
    expect(!count(refresh()), "an unrelated syntax error invalidates recovered sites");

    f.write("left.ts", "export class Desk { post() {} }\n");
    f.write("right.ts", "export class Broker {\n post() {}\n}\n");
    f.write("barrel.ts", "export { Desk as Cart } from './left';\n");
    f.write("caller.ts", "import {Cart} from './barrel';\nconst cart = new Cart();\nexport function save(){cart.post()}\n");
    auto methods = [](const SourceGraph& current) {
        Json result = Json::array();
        for (const auto& link : current.links)
            if (link.path == "caller.ts" && link.kind == "source-call" && link.target == "post")
                result.push_back(Json::array({link.resolution.target_class, link.target_start_line, link.source_symbol}));
        return result;
    };
    expect(methods(refresh()) == Json::array({Json::array({"Desk", 1, "save"})}), "initial class binding");
    f.write("barrel.ts", "export { Broker as Cart } from './right';\n");
    expect(methods(refresh()) == Json::array({Json::array({"Broker", 2, "save"})}),
           "rebind an unchanged method call through an edited export");
    f.write("right.ts", "export class Broker {\n static post() {}\n}\n");
    expect(methods(refresh()).empty(), "static replacement invalidates an instance call");
    f.write("right.ts", "export class Broker {\n\n post() {}\n}\n");
    expect(methods(refresh()) == Json::array({Json::array({"Broker", 3, "save"})}), "moved method definition");
    f.write("right.ts", "export class Broker { reset() {} }\n");
    expect(methods(refresh()).empty(), "removing a method drops prior edges");
    f.write("right.ts", "export class Broker { post() {} }\n");
    f.write("barrel.ts", "import {Broker} from './right'; export class Cart extends Broker {}\n"
                         "export const open = () => new Cart();\n");
    f.write("caller.ts", "import {open} from './barrel'; export function save(){open().post()}\n");
    expect(methods(refresh()) == Json::array({Json::array({"Broker", 1, "save"})}),
           "a factory result can inherit an implementation");
    f.write("patch.ts", "import {Broker} from './right'; Broker.prototype.post = other;\n");
    expect(methods(refresh()).empty(), "a separate module can invalidate a reused prototype");
    f.write("patch.ts", "export const clean = true;\n");
    expect(methods(refresh()) == Json::array({Json::array({"Broker", 1, "save"})}),
           "removing the patch rebinds both unchanged files");
    f.write("barrel.ts", "import {Desk} from './left'; export const open = () => new Desk();\n");
    expect(methods(refresh()) == Json::array({Json::array({"Desk", 1, "save"})}),
           "a different factory result invalidates the old inherited edge");
    f.write("barrel.ts", "import {Desk} from './left'; export const open = () => flag ? new Desk() : null;\n");
    expect(methods(refresh()).empty(), "a factory with multiple outcomes loses its target");
}

void generation_local_imports() {
    // The same bare import can have a different package policy with a
    // shared tsconfig, or a different tsconfig with a shared package.
    const std::vector<std::string> paths{
        "a/first/main.ts", "a/second/main.ts", "a/second/nested/main.ts", "b/main.ts",
        "a/first/near.ts", "a/second/near.ts", "a/second/nested/near.ts", "b/near.ts",
        "tsconfig.json", "a/second/tsconfig.json", "a/package.json", "b/package.json",
        "lib/package.json", "lib/index.ts", "primary.ts", "alternate.ts"};
    std::set<std::string> indexed(paths.begin(), paths.end());
    std::vector<std::string> config(paths.size());
    config[8] = R"({"compilerOptions":{"paths":{"panel":["./primary"]}}})";
    config[9] = R"({"compilerOptions":{"paths":{"panel":["../../alternate"]}}})";
    config[10] = R"({"dependencies":{"widget":"workspace:*"}})";
    config[11] = "{}";
    config[12] = R"({"name":"widget"})";
    const auto verify = [&](bool swapped) {
        std::vector<SourceRelationInputs> inputs(paths.size());
        for (unsigned i = 0; i < 4; ++i)
            for (auto module : {"panel", "widget", "./near"})
                inputs[i].script.push_back({module, "", "", "source-import", 1});
        bind_script_modules(paths, indexed, config, inputs, {});
        for (unsigned i = 0; i < 4; ++i) {
            const auto& imports = inputs[i].imports;
            const bool widget = (i != 3) != swapped;
            const auto alias = !swapped && (i == 1 || i == 2) ? "alternate.ts" : "primary.ts";
            expect(imports.size() == (widget ? 3u : 2u) &&
                   imports.front().candidates == std::vector<std::string>{alias} &&
                   (!widget || imports[1].candidates == std::vector<std::string>{"lib/index.ts"}) &&
                   imports.back().candidates == std::vector<std::string>{paths[i + 4]},
                   "module resolution crossed a directory, compiler, package or generation boundary");
        }
    };
    verify(false);
    std::swap(config[10], config[11]);
    indexed.erase(paths[9]);
    verify(true);

    SourceRelationInputs calls;
    calls.references.push_back({"local", "b/main.ts", "run", 1, "source-call"});
    calls.references.push_back({"local", "b/main.ts", "run", 2, "source-callback"});
    for (unsigned i = 0; i < 3; ++i)
        calls.bindings.push_back({"local", "run", paths[i], "", 1, 1, "syntax-declaration", "", 1});
    const auto ambiguous = resolve_source_relations({calls}, indexed);
    expect(ambiguous.size() == 1 && ambiguous.front().status == "ambiguous" &&
           ambiguous.front().resolved_path.empty(), "a third declaration or callback hid ambiguity");
    calls.bindings.resize(1);
    indexed.insert("alias/../primary.ts");
    calls.imports.push_back({"b/main.ts", "bad", {"alias/../primary.ts"}, 3});
    const auto unique = resolve_source_relations({calls}, indexed);
    expect(unique.size() == 3 && unique[0].resolved_path == paths[0] &&
           unique[1].resolved_path == paths[0] && unique[2].status == "unresolved",
           "repeated targets bypassed path validation or retained ambiguity");
}

void module_impact(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("package.json", R"({"workspaces":["apps/*","lib/*"]})");
    f.write("apps/a/package.json", R"({"name":"workbench"})");
    f.write("lib/actions/package.json", R"({"name":"@local/actions","exports":{"./start":"./src/init.ts"}})");
    f.write("lib/actions/src/init.ts", "export function startTask() {}\n");
    f.write("apps/a/tsconfig.json", R"({"extends":"./tsconfig.base.json"})");
    f.write("apps/a/tsconfig.base.json", R"({// local rules
        "compilerOptions":{"baseUrl":".","paths":{"ui/*":["src/*"],"deny/*":["../../../../*"]},},})");
    f.write("apps/b/tsconfig.json", R"({"compilerOptions":{"paths":{"ui/*":["kit/*"]}}})");
    f.write("apps/a/src/public/index.ts", "export { Screen as View } from '../screen';\nexport * from '../runner';\n");
    f.write("apps/a/src/runner.ts", "export function runBatch() { return 1; }\n");
    f.write("apps/a/src/screen.tsx", "export function Screen() { return <span/>; }\n");
    f.write("apps/b/kit/public.tsx", "export function View() { return <aside/>; }\n");
    f.write("apps/a/view.tsx", "import {View as Pane, runBatch as launch} from 'ui/public';\n"
        "import {startTask} from '@local/actions/start';\nexport const render = () => <Pane/>;\nlaunch();\nstartTask();\n");
    f.write("apps/b/view.tsx", "import { View } from 'ui/public';\nexport const Root = () => <View/>;\n");
    f.write("apps/a/tests/run.spec.ts", "import * as api from 'ui/public';\napi.runBatch();\napi.runBatch();\n");
    f.write("apps/a/src/utility.ts", "export function test() {}\n");
    for (int i = 0; i < 4; ++i)
        f.write("apps/a/tests/unit" + std::to_string(i) + ".ts", "import { test } from '../src/utility'; test();\n");
    f.write("apps/a/trap.ts", "import type {runBatch} from 'ui/public';\nrunBatch();\n");
    f.write("apps/a/locals.ts", "import {runBatch} from 'ui/public';\nfunction test(runBatch: any) {runBatch();}\n");
    f.write("apps/a/text.ts", "import {runBatch} from 'ui/public';\nconst text='runBatch()'; // runBatch()\nother.runBatch();\n");
    f.write("apps/a/unknown.ts", "import {runBatch} from 'deny/secret'; runBatch();\n");
    f.write("apps/a/start.ts", "import {render} from './view';\nrender();\n");
    f.write("apps/a/cycle.ts", "export * from './cycle';\nexport * from './src/runner';\n");
    f.write("apps/a/conflict.ts", "export * from './src/runner';\nexport * from './alternative';\n");
    f.write("apps/a/alternative.ts", "export function runBatch() {}\n");
    f.write("apps/a/invalid.ts", "import {runBatch} from './cycle'; runBatch();\n"
        "import {runBatch as alt} from './conflict'; alt();\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    RetrievalSession session(binding.generated_snapshot, true);
    const auto report = session.inspect("apps/a/src/runner.ts", "runBatch");
    const auto& impact = report.at("relation_page").at("impact");
    expect(impact.at("call_sites") == 3 && impact.at("direct_files") == 2 &&
           impact.at("test_or_example_files") == 1 && impact.at("indirect_files_observed") == 1 &&
           impact.at("indirect_examples")[0].at("via") == "apps/a/view.tsx" &&
           impact.at("exhaustive") == false, "direct calls and bounded indirect review");
    expect(session.inspect("lib/actions/src/init.ts", "startTask").at("relations").at("total") == 1,
           "explicit workspace export");
    expect(session.inspect("apps/a/src/screen.tsx", "Screen").at("relations").at("items")[0].at("path") == "apps/a/view.tsx" &&
           session.inspect("apps/b/kit/public.tsx", "View").at("relations").at("items")[0].at("path") == "apps/b/view.tsx",
           "each application resolves its own paths and barrels");
    expect(session.inspect("apps/a/text.ts", "absent").at("relation_page").at("impact").at("coverage") ==
           "no-indexed-sites", "zero indexed sites is not an absence guarantee");
    expect(session.inspect("README.md", "unknown").at("relation_page").at("impact").at("coverage") ==
           "symbol-analysis-unsupported", "unsupported symbol inspection is explicit");
    SourceDiscoveryIndex index(binding);
    for (const auto* question : {"Which test helpers call runBatch from apps/a/src/runner.ts?", "Which test helpers call runBatch?", "Where is runBatch called?"}) {
        auto result = index.context_at_snapshot(binding, question);
        const auto& bodies = result.at("context").at("bodies");
        expect(bodies[0].at("target_symbol") == "runBatch" && bodies[0].at("caller_files") == 2 &&
               bodies[0].at("call_sites") == 3 &&
               std::count_if(bodies.begin(), bodies.end(), [](const Json& body) {
                   return body.value("range_origin", "") == "declared-reference-site" &&
                          body.value("relation_kind", "") == "source-call";
               }) == 2, "usage questions return real call lines and total");
    }
    const auto partial = index.selected_context_at_snapshot(binding, "Who calls runBatch?");
    expect(partial.dump().find("caller_files") == std::string::npos, "no caller inference from an old graph");
}

void jsx_controls(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("kit/rows.tsx", "import { Table } from 'antd';\nexport function ListTable<T>() { return <Table />; }\n"
            "export function UnusedFilter() { return <input />; }\n");
    f.write("kit/action.jsx", "export default function AddDialog() { return <button />; }\n");
    f.write("kit/fields/index.tsx", "export const SearchFilter = () => <input />;\n");
    f.write("kit/button.tsx", "const Button = () => <button />;\nexport { Button as Trigger };\n");
    f.write("buttons.tsx", "import { Trigger as Click } from './kit/button';\nconst view = <Click />;\n");
    f.write("00.test.tsx", "import { ListTable } from './kit/rows';\nconst sample = <ListTable />;\n");
    f.write("kit/demo.tsx", "export function DemoTable() { return <table />; }\n");
    f.write("00.spec.jsx", "import { DemoTable } from './kit/demo';\nconst sample = <DemoTable />;\n");
    const auto secret = "sk-" + std::string(64, 'Q');
    f.write("kit/notice.tsx", "export function NoticePanel() {\n  const key = \"" + secret +
            "\";\n  return <aside />;\n}\n");
    f.write("notice.tsx", "import { NoticePanel } from './kit/notice';\nconst view = <NoticePanel />;\n");
    f.write("one.tsx", "import { ListTable as Rows, UnusedFilter } from './kit/rows.js';\n"
            "import Action from './kit/action';\nimport * as Fields from './kit/fields';\n"
            "export const View = () => <><Rows<number> />\n<Action></Action>\n<Fields.SearchFilter /></>;\n");
    f.write("two.jsx", "import { ListTable } from './kit/rows';\nimport Other from './kit/action.jsx';\n"
            "export function OtherView() { return <><ListTable />\n<Other /></>; }\n");
    f.write("shadow.tsx", "import { ListTable } from './kit/rows';\n"
            "function Page({ListTable}: Props) { return <ListTable />; }\n");
    f.write("unused.tsx", "import type { ListTable } from './kit/rows';\n"
            "const text = '<ListTable />'; // <ListTable />\nconst Page = () => <ListTable />;\n");
    f.write("ambiguous/button.jsx", "export function TinyButton() {return <button />;}\n");
    f.write("ambiguous/button.tsx", "export function TinyButton() {return <button />;}\n");
    f.write("ambiguous/page.tsx", "import { TinyButton } from './button';\nconst page = <TinyButton />;\n");
    f.write("kit/single.tsx", "export function DialogFilterTable() { return <table />; }\n");
    f.write("single.tsx", "import { DialogFilterTable } from './kit/single';\n"
            "const page = <><DialogFilterTable />\n<DialogFilterTable />\n<DialogFilterTable /></>;\n");
    for (int i = 0; i < 12; ++i)
        f.write("style" + std::to_string(i) + ".css",
                ".ant-theme .shared-ui-components .tables .filters .forms .dialogs { color: red; }\n");
    f.write("docs/guide.md", "# Shared UI components\n\nDocumentation for reusable controls and forms.\n");
    f.publish();
    SourceDiscoveryIndex index(f.options);
    const auto shared = index.context(f.options,
        "Which shared Ant Design UI components implement table filters and dialogs across several screens?");
    const auto& ranked = shared.at("results")[0].at("candidates");
    expect(ranked.size() <= 8 && ranked.size() >= 2 &&
           ranked[0].at("jsx_consumer_files") == 2 && ranked[1].at("jsx_consumer_files") == 2 &&
           std::set<std::string>{ranked[0].at("path"), ranked[1].at("path")} ==
               std::set<std::string>{"kit/rows.tsx", "kit/action.jsx"},
           "shared component declarations must outrank styles, unused imports and repeated tags in one file");
    const auto graph = load_source_graph(f.options);
    const auto edges = [&](const std::string& path, int line, const std::string& name, const std::string& owner, int start) {
        return std::count_if(graph.links.begin(), graph.links.end(), [&](const GraphLink& link) {
            return link.path == path && link.kind == "source-jsx" && link.status == "resolved" &&
                link.line == line && link.target == name && link.resolved_path == owner &&
                link.target_start_line == start && link.target_end_line >= start;
        });
    };
    expect(edges("one.tsx", 4, "ListTable", "kit/rows.tsx", 2) == 1 &&
           edges("one.tsx", 5, "AddDialog", "kit/action.jsx", 1) == 1 &&
           edges("one.tsx", 6, "SearchFilter", "kit/fields/index.tsx", 1) == 1 &&
           edges("two.jsx", 3, "ListTable", "kit/rows.tsx", 2) == 1, "JSX aliases, generics, defaults and namespaces");
    expect(std::count_if(graph.links.begin(), graph.links.end(), [](const GraphLink& link) {
        return link.kind == "source-jsx" && link.status == "resolved";
    }) == 12, "no closing tags, type imports, shadowed or ambiguous names may count as uses");
    const auto masked = index.context(f.options, "NoticePanel");
    const auto& notice = masked.at("context").at("bodies")[0];
    expect(notice.at("range_origin") == "jsx-declaration-window" && notice.at("state") == "complete" &&
           notice.at("text").get<std::string>().find(secret) != std::string::npos,
           "JSX declaration must include the original literal");
    const auto names = index.query(f.options, {"Where is Button used?", "Where is DemoTable used?",
        "shared TypeScript UI components for tables and dialogs"});
    const auto& button = names["results"][0]["candidates"][0];
    expect(button.at("target_symbol") == "Button" && button.at("jsx_consumer_files") == 1 &&
           edges("buttons.tsx", 2, "Button", "kit/button.tsx", 1) == 1, "single-word name with export and import aliases");
    expect(!names["results"][1]["candidates"][0].contains("jsx_consumer_files"), "test-only sites do not imply product use");
    expect(names["results"][2]["candidates"][0].at("jsx_consumer_files") == 2,
           "a language name in a broad question must not require a matching component");
    const auto incoming = index.context(f.options, "Where is ListTable used?");
    expect(incoming.at("context").at("bodies")[0].at("jsx_consumer_files") == 2, "test files do not count as consumers");
    expect(incoming.at("context").at("bodies")[0].at("jsx_reference_sites") == 2,
           "test-only and shadowed tags must not contribute to the usage total");
    const auto& inventories = incoming.at("context").at("relation_inventories");
    expect(std::any_of(inventories.begin(), inventories.end(), [](const Json& inventory) {
        return inventory.at("path") == "kit/rows.tsx" && inventory.at("scope") == "incoming-declared-references" &&
               inventory.at("total") == 2;
    }), "the incoming inventory and JSX usage counter must share the same site policy");
    const auto repeated = index.context(f.options, "Where is DialogFilterTable used?");
    const auto& declaration = repeated.at("context").at("bodies")[0];
    expect(declaration.at("jsx_consumer_files") == 1 && declaration.at("jsx_reference_sites") == 3,
           "uses on three lines in the same consumer are distinct sites but only one consuming file");
    expect(incoming.at("context").at("bodies")[0].at("start_line") == 2 &&
           incoming.at("context").at("bodies")[0].at("end_line") == 2 &&
           incoming.at("context").at("bodies")[0].at("text") == "export function ListTable<T>() { return <Table />; }\n",
           "the selected declaration excludes adjacent imports and unrelated definitions");
    std::set<std::string> sites;
    for (const auto& body : incoming.at("context").at("bodies"))
        if (body.value("relation_kind", "") == "source-jsx" && body.value("target_symbol", "") == "ListTable")
            sites.insert(body.at("path"));
    expect(sites == std::set<std::string>{"one.tsx", "two.jsx"}, "deliver the JSX sites, including the alias");
    const auto controls = index.query(f.options, {"Which common table and dialog controls are reused across sections?",
        "CSS styles for shared dialog controls and tables", "Documentation for shared UI components"});
    expect(controls["results"][0]["candidates"][0]["path"].get<std::string>().starts_with("kit/"), "shared controls paraphrase");
    expect(controls["results"][1]["candidates"][0]["path"].get<std::string>().ends_with(".css"), "style query stays on CSS");
    expect(controls["results"][2]["candidates"][0]["path"] == "docs/guide.md", "documentation query stays on docs");
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    SourceDiscoveryIndex reader(binding);
    const auto partial = reader.selected_context_at_snapshot(binding, "Where is ListTable used?");
    expect(partial.at("context").at("relations").empty() && partial.dump().find("jsx_consumer_files") == std::string::npos,
           "selected-only verification does not reuse graph counts from a prior generation");
}

void source_language_relation_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("pkg/worker.py", "def reconcile_queue():\n    return 1\n");
    f.write("other/worker.py", "def reconcile_queue():\n    return 2\n");
    f.write("pkg/use.py", "from .worker import reconcile_queue as run\n\ndef dispatch():\n    return run()\n");
    f.write("pkg/shadow.py", "from .worker import reconcile_queue as run\n\ndef nested(run):\n    return run()\n");
    f.write("collision/worker.py", "def reconcile_queue():\n    return 3\n");
    f.write("collision/worker/__init__.py", "def reconcile_queue():\n    return 4\n");
    f.write("collision/use.py", "from .worker import reconcile_queue as run\nrun()\n");
    f.write("native/worker.c", "int native_worker(\n    const int value\n) {\n    return value + 1;\n}\n");
    f.write("jvm/src/test/QueueTest.kt", "class QueueTest {\n    @Test\n    fun `checks status`() {\n    }\n}\n");
    f.write("jvm/settings.gradle.kts", "rootProject.name = \"sample\"\ninclude(\":core\")\n");
    f.write("jvm/app/build.gradle.kts", "dependencies {\n    implementation(project(\":core\"))\n"
        "    implementation(libs.http.client)\n}\n");
    f.write("jvm/gradle/libs.versions.toml", "[libraries]\nhttp-client = \"example:client:1\"\n");
    f.write("legacy/settings.gradle", "include ':core'\n");
    f.write("legacy/build.gradle", "dependencies {\n    implementation project(':core')\n"
        "    implementation(libs.http.client)\n}\n");
    f.write("legacy/gradle/libs.versions.toml", "[libraries]\nhttp_client = \"example:client:2\"\n");
    f.write("sql/schema.sql", "CREATE TABLE billing.jobs (id bigint PRIMARY KEY);\n"
        "CREATE VIEW billing.active AS SELECT id FROM billing.jobs;\n"
        "CREATE TABLE \"Billing\".\"Mixed\" (id bigint);\n");
    f.write("sql/archive.sql", "CREATE TABLE archive.jobs (id bigint PRIMARY KEY);\n");
    f.write("sql/query.sql", "SELECT * FROM billing.active;\n"
        "WITH jobs AS (SELECT id FROM billing.jobs) SELECT * FROM jobs;\n"
        "SELECT * FROM jobs;\nUPDATE \"Billing\".\"Mixed\" SET id = 3;\n");
    f.write("tools/verify.sh", "verify_build() { echo ok; }\n");
    f.write("app/tools/verify.sh", "verify_app() { echo ok; }\n");
    f.write(".github/workflows/verify.yml", "name: Verify\non: push\ndefaults:\n  run:\n    working-directory: app\n"
        "jobs:\n  run:\n    runs-on: ubuntu-latest\n    steps:\n      - run: |\n          bash tools/verify.sh\n"
        "      - run: bash tools/$SCRIPT.sh\n      - shell: pwsh\n        run: bash tools/verify.sh\n");
    f.write(".gitlab-ci.yml", "verify:\n  script: [sh tools/verify.sh]\n"
        "dynamic:\n  script: [cd app, sh tools/verify.sh]\n");
    f.write(".buildkite/pipeline.yml", "steps:\n  - command: ./tools/verify.sh\n");
    f.write("Dockerfile", "FROM alpine AS build\nRUN echo ok\nFROM scratch\nCOPY --from=build /out /in\n"
        "COPY --from=vendor/tools:latest /out /ext\nCOPY --from=later /out /future\nFROM alpine AS later\n");
    f.write("other/Dockerfile", "FROM alpine AS build\n");
    f.publish();

    const auto graph = load_source_graph(f.options);
    const auto edge = [&](std::string_view from, std::string_view kind, std::string_view symbol,
                          std::string_view to, int source_line, int target_line) {
        return std::count_if(graph.links.begin(), graph.links.end(), [&](const GraphLink& link) {
            return link.path == from && link.kind == kind && link.target == symbol && link.resolved_path == to &&
                link.status == "resolved" && link.line == source_line && link.target_start_line == target_line;
        });
    };
    const auto links_from = [&](std::string_view from, std::string_view kind) {
        return std::count_if(graph.links.begin(), graph.links.end(), [&](const GraphLink& link) {
            return link.path == from && link.kind == kind;
        });
    };
    expect(edge("pkg/use.py", "source-import", "reconcile_queue", "pkg/worker.py", 1, 1) == 1,
           "Python import resolves to the named declaration in its own package");
    expect(edge("pkg/use.py", "source-call", "reconcile_queue", "pkg/worker.py", 4, 1) == 1,
           "Python alias call has its own source line and kind");
    expect(edge("pkg/shadow.py", "source-import", "reconcile_queue", "pkg/worker.py", 1, 1) == 1 &&
           links_from("pkg/shadow.py", "source-call") == 0 && links_from("collision/use.py", "source-call") == 0,
           "Python shadowing and a module/package collision cannot produce a call edge");
    expect(edge("jvm/app/build.gradle.kts", "source-reference", ":core", "jvm/settings.gradle.kts", 2, 2) == 1 &&
           edge("legacy/build.gradle", "source-reference", ":core", "legacy/settings.gradle", 2, 1) == 1,
           "Kotlin and Groovy Gradle DSLs resolve module declarations in the correct build");
    expect(edge("jvm/app/build.gradle.kts", "source-reference", "libs.http.client", "jvm/gradle/libs.versions.toml", 3, 2) == 1 &&
           edge("legacy/build.gradle", "source-reference", "libs.http.client", "legacy/gradle/libs.versions.toml", 3, 2) == 1,
           "Gradle accessors follow their own build's catalog and normalize alias separators");
    expect(edge("sql/query.sql", "source-reference", "billing.active", "sql/schema.sql", 1, 2) == 1 &&
           edge("sql/query.sql", "source-reference", "billing.jobs", "sql/schema.sql", 2, 1) == 1 &&
           edge("sql/query.sql", "source-reference", "Billing.Mixed", "sql/schema.sql", 4, 3) == 1,
           "SQL references bind view, table and quoted schema declarations");
    expect(std::count_if(graph.links.begin(), graph.links.end(), [](const GraphLink& link) {
        return link.path == "sql/query.sql" && link.target == "jobs" && link.line == 3 && link.status == "ambiguous";
    }) == 1 && links_from("sql/query.sql", "source-reference") == 4,
        "SQL CTEs and ambiguous unqualified names do not invent database links");
    expect(edge(".github/workflows/verify.yml", "source-reference", "tools/verify.sh", "app/tools/verify.sh", 11, 0) == 1 &&
           links_from(".github/workflows/verify.yml", "source-reference") == 1 &&
           edge(".gitlab-ci.yml", "source-reference", "tools/verify.sh", "tools/verify.sh", 2, 0) == 1 &&
           edge(".buildkite/pipeline.yml", "source-reference", "./tools/verify.sh", "tools/verify.sh", 2, 0) == 1,
           "CI links use the literal script and correct working directory, without dynamic shell evaluation");
    expect(edge("Dockerfile", "source-reference", "build", "Dockerfile", 4, 1) == 1 &&
           links_from("Dockerfile", "source-reference") == 1,
           "Docker COPY resolves only earlier stages of the same file");

    const auto facts = read_file(f.options.out_root / kGeneratedDir / "facts.jsonl");
    for (const auto* kind : {"kotlin-test-case", "c-function", "shell-function", "dockerfile-stage"})
        expect(facts.find(kind) != std::string::npos, "structured declarations missing from published facts");
    SourceDiscoveryIndex index(f.options);
    for (const auto* query : {"Who calls reconcile_queue?", "Where is reconcile_queue invoked?"}) {
        const auto context = index.context(f.options, query).at("context");
        const auto& bodies = context.at("bodies");
        expect(std::any_of(bodies.begin(), bodies.end(), [](const Json& body) {
            return body.value("relation_kind", "") == "source-call" && body.at("path") == "pkg/use.py" &&
                   body.at("start_line") == 4 && body.at("text") == "    return run()\n";
        }), "usage query returns the exact alias call body with its relation kind");
    }
    const auto imports = index.context(f.options, "Which files import reconcile_queue?").at("context");
    const auto& relations = imports.at("relations");
    expect(relations.size() == 2 && std::all_of(relations.begin(), relations.end(), [](const Json& edge) {
        return edge.at("direction") == "incoming" && edge.at("kind") == "source-import" &&
               edge.at("target_path") == "pkg/worker.py" && edge.at("source_line") == 1;
    }), "both importers count as evidence even though only one calls the function");
}

void bound_inventory_checks(const Fixture& f) {
    // A bound snapshot supplies the admitted inventory, never proof of
    // what is still on disk. Keep the file size and timestamp unchanged.
    auto bound = f.options;
    bound.generated_snapshot = GeneratedSnapshot::load(bound);
    const auto replace = [](const fs::path& path, const std::string& bytes) {
        const auto time = fs::last_write_time(path);
        std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
        fs::last_write_time(path, time);
    };
    const auto generated = bound.out_root / kGeneratedDir;
    const auto manifest = generated / "manifest.json";
    auto bytes = read_file(manifest);
    const auto optional = bytes.find("\"source_routing\"");
    expect(optional != std::string::npos, "automatic fixture includes routing inventory");
    bytes[optional + 1] = 'x';
    replace(manifest, bytes);
    rejected([&] { (void)assess_source_discovery_freshness(bound); }, "stale-index");
    bytes[optional + 1] = 's';
    replace(manifest, bytes);
    const auto routing = bound.out_root / kSourceRoutingFile;
    const auto original = read_file(routing);
    expect(!original.empty(), "fixture has routing data");
    auto changed = original;
    changed.front() ^= 1;
    replace(routing, changed);
    const auto stale = assess_source_discovery_freshness(bound);
    expect(!stale.current && !stale.fully_verified && stale.stale_files > 0,
           "same-size optional artifact edits are never served from a bound snapshot");
    replace(routing, original);
    expect(assess_source_discovery_freshness(bound).fully_verified, "restored publication verifies again");
}

Json reference_lookup(const std::string& name) {
    return {{"view", "contract-lookup"}, {"keys", Json::array({
        {{"protocol", "sql"}, {"role", "reference"}, {"name", name}}
    })}};
}

void contract_lookup_checks(const fs::path& parent) {
    Fixture f(parent);
    for (int i = 0; i < 19; ++i)
        f.write("src/piece" + std::to_string(i) + ".sql", "CREATE TABLE api.ledger (amount INT);\n");
    f.write("src/one.sql", "CREATE TABLE freight.pallets (label TEXT);\n");
    f.write("src/note.sql", "-- freight.pallets\nSELECT 1;\n");
    f.write("src/wrong.sql", "CREATE TABLE bulk.pallets (label TEXT);\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    SourceDiscoveryIndex reader(binding);
    const auto ledger = reader.contracts_at_snapshot(binding, reference_lookup("api.ledger")).at("analysis");
    expect(ledger.at("files_checked") == 16 && ledger.at("candidates_truncated") &&
           ledger.at("observed") == 16 && ledger.at("next_cursor").is_null(), "bounded contract file selection");
    const auto lookup = reference_lookup("freight.pallets");
    const auto reply = reader.contracts_at_snapshot(binding, lookup);
    const auto& page = reply.at("analysis");
    expect(reply.at("snapshot_id") == binding.generated_snapshot->id() && reply.at("verification_paths").size() == 2 &&
           page.at("files_checked") == 2 && !page.at("candidates_truncated") &&
           page.at("observed") == 1 && page.at("items")[0].at("path") == "src/one.sql",
           "a text match alone is insufficient, and even discarded files must be verified");
    auto other = binding;
    other.generated_snapshot = GeneratedSnapshot::load(f.options);
    rejected([&] { reader.contracts_at_snapshot(other, lookup); }, "source-discovery-binding-mismatch");
    rejected([&] { reader.contracts_at_snapshot(binding, reference_lookup("pallets\" OR \"ledger")); },
             "invalid-inspect-view");
    rejected([&] { validate_inspection(lookup, ""); }, "invalid-inspect-view");
    Json many = Json::array();
    for (int i = 0; i < 9; ++i)
        many.push_back(reference_lookup("freight.item" + std::to_string(i)).at("keys")[0]);
    many.push_back(many.front());
    bool truncated = false;
    const auto request = contract_lookup_request(many, truncated);
    expect(truncated && valid_contract_lookup(request) && request.at("keys").size() == 8,
           "contract keys are bounded independently of item pagination");
    f.write("src/note.sql", "-- freight.pallets\nSELECT 2;\n");
    rejected([&] { reader.contracts_at_snapshot(binding, lookup); });
}

void clipped_definition_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    std::string line;
    for (int i = 0; i < 140; ++i) line += "copperBeacon();";
    f.write("src/primary.js", line + "function copperBeacon(){return 1;}\n");
    f.write("src/preview.js", "export const preview='copperBeacon on secondary screen';\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    SourceDiscoveryIndex reader(binding, f.base / "cache");
    const auto before = reader.selected_context_at_snapshot(binding, "copperBeacon");
    const auto& lead = before.at("context").at("bodies").front();
    expect(lead.at("path") == "src/primary.js" && lead.at("start_line") == 1 &&
           lead.at("end_line") == 1 && lead.at("byte_end") < line.size(),
           "the fixture must clip the first line before its declaration");
    f.write("src/preview.js", "export const preview='updated';\n");
    rejected([&] { reader.selected_context_at_snapshot(binding, "copperBeacon"); },
             "source-read-hash-mismatch");
}

void large_automatic_source_checks(const fs::path& parent) {
    clipped_definition_checks(parent);
    SourceFactPathResult tiny_files;
    tiny_files.paths.resize(8192);
    tiny_files.text_bytes = tiny_files.paths.size();
    expect(!needs_source_file_routing(tiny_files), "small files within the eager read budget use direct fragments");
    tiny_files.paths.emplace_back("last");
    expect(exceeds_eager_source_work(tiny_files), "many tiny files reuse their verified file vocabulary");
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    const std::string padding = "/*" + std::string(2 * 1024 * 1024 - 5, ' ') + "*/\n";
    for (int i = 0; i < 33; ++i) f.write("fillers/unit" + std::to_string(i) + ".js", padding);
    for (int i = 0; i < 20; ++i) f.write("parts/unit" + std::to_string(i), "Orchardcommon noun\n");
    for (int i = 0; i < 22; ++i) f.write("packages/p" + std::to_string(i) + "/vitest.config.ts",
        "const WORKSPACE_ROOT = '../..';\nexport const workspaceTest = 'file';\n");
    f.write("pnpm-workspace.yaml", "packages:\n  - 'packages/*'\n  - 'apps/*'\n");
    f.write("package.json", "{\"private\":true,\"scripts\":{\"build-package\":\"turbo run build-package\"}}\n");
    const std::string last = "first line\n" + std::string(2100, ' ') +
        "\nThe Quillmarimba identifier crosses the final archive boundary. Лимонник cr\xc3\xa8me.\n";
    f.write("zz/final", last);
    f.write("batch/a.custom", "RoutedBatch before\n");
    const std::string tail = "RoutedBatch second\n";
    const std::string owner_text = "export function pineBridge() { return 'pineBridge'; }\n";
    const std::string example_text = "export const preview = 'pineBridge in an old preview';\n";
    f.write("batch/owner.js", owner_text);
    f.write("batch/preview.js", example_text);
    f.write("batch/b.custom", tail);
    const std::string broken = "int incomplete( { return BrokenRouteMarker;\n";
    f.write("batch/syntax.cpp", broken);
    f.write("src/owners.ts", "export class Grove {\n  harvest() {}\n  plant() {}\n}\n");
    f.write("src/harbor.sql", "CREATE TABLE depot.manifests (key INT);\n");
    f.write("src/billing.cpp", billing_source());
    f.write("ui/rows.tsx", "export const FruitTable = () => <table />;\n");
    f.write("ui/front.tsx", "import { FruitTable as Rows } from './rows';\nconst view = <Rows />;\n");
    f.write("ui/back.jsx", "import { FruitTable } from './rows';\nconst view = <FruitTable />;\n");
    for (int i = 0; i < 20; ++i)
        f.write("theme/part" + std::to_string(i) + ".css", ".shared-ui-controls .tables { padding: 0; }\n");
    discovery_test::add_property_routes(f);
    discovery_test::add_action_routes(f);
    discovery_test::add_dispatch_routes(f);
    native_definition_sources(f);
    depot_sources(f, 20);
    terminology_sources(f);
    glossary_sources(f);
    behavior_sources(f);
    scoped_operation_sources(f);
    call_hint_sources(f);
    f.write("manual/receipts.md", "A customer requesting duplicate luggage receipts uses `make_copy_slip`.\n");
    for (int i = 0; i < 20; ++i)
        f.write("manual/part" + std::to_string(i) + ".md", "Luggage receipts and luggage tags.\n");
    f.write("src/store.cpp", sharing_code);
    for (int i = 0; i < 22; ++i)
        f.write("manual/resource" + std::to_string(i) + ".md", "Multiple threads share a lazy resource.\n");
    f.write("desk/desk.cpp", "void make_copy_slip() { print(); }\n");
    f.write("manual/guide.md", "# Documentation\n\nShared controls for entries in the orchard.\n");
    const auto secret = "sk-" + std::string(64, 'Q');
    f.write("private.custom", "RoutedWitness\nRoutedquarantine " + secret + "\nRoutedConclusion\n");
    f.publish();
    bound_inventory_checks(f);
    const auto routing = f.options.out_root / kSourceRoutingFile;
    expect(fs::exists(routing), "large automatic publication has a file vocabulary");
    const auto terms = read_file(routing);
    expect(terms.find("Routedquarantine") != std::string::npos, "literal lines enter the file vocabulary");
    {
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(f.options);
        const auto cache = f.base / "route-cache";
        auto reader = std::make_unique<SourceDiscoveryIndex>(binding, cache);
        const auto paired = reader->contracts_at_snapshot(binding, reference_lookup("depot.manifests"));
        expect(paired.at("analysis").at("items").size() == 1 &&
               paired.at("analysis").at("items")[0].at("path") == "src/harbor.sql",
               "contract discovery supports file vocabulary routing");
        const auto metrics = reader->preparation_metrics();
        expect(metrics.at("freshness_ms").get<double>() >= 0 && metrics.at("routing_ms").get<double>() >= 0 &&
               metrics.at("terminology_ms").get<double>() >= 0 &&
               metrics.at("freshness_ms").get<double>() + metrics.at("routing_ms").get<double>() +
               metrics.at("terminology_ms").get<double>() <= metrics.at("preparation_ms").get<double>(),
               "preparation reports distinct validation, routing and terminology phases");
        const auto property = discovery_test::check_property_routes(f, *reader, binding);
        discovery_test::check_action_routes(*reader, binding);
        discovery_test::check_dispatch_routes(*reader, binding);
        check_native_definitions(*reader, binding, true);
        check_terminology_route(*reader, binding, true);
        check_glossary_route(*reader, binding, true);
        check_behavior_route(*reader, binding, true);
        check_scoped_operations(*reader, binding, true);
        check_call_hints(*reader, binding, true);
        const auto sharing = reader->context_at_snapshot(binding, sharing_question).at("context");
        expect(sharing.at("file_coverage").at("verified_files") == 16 &&
               sharing.at("file_coverage").at("more_matching_files") == true &&
               sharing.at("bodies").at(3).at("path") == "src/store.cpp" &&
               sharing.at("bodies").at(3).at("text") == sharing_code,
               "an operation outside the leading lexical files shares the original verification budget");
        const auto result = reader->context_at_snapshot(binding, "Quillmarimba");
        expect(result.at("selected_source_bytes").get<std::size_t>() > kSourceIndexBytes &&
               result.at("source_bytes").get<std::size_t>() < kSourceIndexBytes &&
               result.at("refinement_source_bytes") == last.size(), "bounded file routing covers a larger source corpus");
        const auto& body = result.at("context").at("bodies")[0];
        const auto begin = body.at("byte_start").get<std::size_t>();
        const auto end = body.at("byte_end").get<std::size_t>();
        expect(result.at("results")[0].at("candidates")[0].at("path") == "zz/final" && begin > 384 &&
               end > begin && end - begin <= 1024 && body.at("text") == last.substr(begin, end - begin) &&
               body.at("text").get_ref<const std::string&>().find("Quillmarimba") != std::string::npos &&
               result.at("context").at("file_coverage").at("matching_files_complete") == true,
               "rare body-only marker in the final file returns exact verified source");
        RetrievalSession session(binding.generated_snapshot, false);
        const auto sample = session.inspect("zz/final").at("records");
        expect(sample.size() == 1 && sample[0].at("record_type") == "source-text" && sample[0].at("end_line") == 1,
               "routed Brief retains one real lexical locator");
        const auto symbols = session.inspect("src/owners.ts").at("records");
        expect(std::count_if(symbols.begin(), symbols.end(), [](const Json& row) {
            return row.at("record_type") == "ts-method";
        }) == 2, "file routing keeps every structural declaration");
        const auto plant = reader->context_at_snapshot(binding, "Grove.plant").at("context");
        expect(plant.at("bodies").front().at("text") == "  plant() {}\n" &&
               plant.at("bodies").front().value("target_symbol", "") == "plant" &&
               plant.at("file_coverage").at("verified_files") <= 16,
               "a qualified member stays within the routed file window");
        const Json read = {{"schema_version", "shin.source-read-request.v2"}, {"snapshot_id", session.freshness().snapshot_id},
                           {"file_paths", Json::array({"zz/final"})}};
        expect(session.read_selected(read.dump()).at("evidence").at("bodies")[0].at("text") == last, "large corpus exact file read");
        const auto broad = reader->context_at_snapshot(binding, "Orchardcommon").at("context");
        expect(broad.at("collection_complete") == false && broad.at("file_coverage").at("more_matching_files") == true &&
               broad.at("file_coverage").at("verified_files") == 16, "bounded broad query reports its file window");
        const auto ui = reader->context_at_snapshot(binding, "shared UI controls for tables").at("context");
        expect(ui.at("file_coverage").at("verified_files") == 16 &&
               ui.at("file_coverage").at("more_matching_files") == true &&
               ui.at("bodies")[0].at("target_symbol") == "FruitTable" &&
               ui.at("bodies")[0].at("jsx_consumer_files") == 2,
               "a JSX owner shares the file window even when styles occupy all lexical slots");
        const auto guide = reader->context_at_snapshot(binding, "documentation for shared UI controls and tables").at("context");
        expect(guide.at("file_coverage").at("verified_files") == 16 &&
               guide.at("bodies")[0].at("path") == "manual/guide.md",
               "documentation is a routing hint before subject matching in the verified fragments");
        for (const auto* query : {"Where are workspace packages declared and built from the root?",
                                  "Which root manifests define monorepo packages and build tasks?"}) {
            const auto context = reader->context_at_snapshot(binding, query).at("context");
            const auto& returned = context.at("bodies");
            expect(context.at("file_coverage").at("verified_files") == 16 &&
                   context.at("file_coverage").at("workspace_configuration_files") == 2,
                   "workspace configuration shares the existing candidate window");
            expect(returned.size() >= 2 && std::set<std::string>{returned[0].at("path").get<std::string>(),
                   returned[1].at("path").get<std::string>()} ==
                   std::set<std::string>{"package.json", "pnpm-workspace.yaml"},
                   "verified root configurations precede repeated test configuration references");
        }
        const auto vitest = reader->context_at_snapshot(binding, "Where does Vitest configure its workspace test root?").at("context");
        expect(!vitest.at("file_coverage").contains("workspace_configuration_files") &&
               vitest.at("bodies")[0].at("path").get<std::string>().ends_with("/vitest.config.ts"),
               "a specific test configuration question keeps its source route");
        const auto invoice = reader->context_at_snapshot(binding, "Where are invoice rows compared between ledgers?");
        const auto same_terms = reader->query_at_snapshot(binding, {"invoice rows compared between ledgers"});
        const auto& selected = invoice.at("context").at("bodies")[0];
        // The three UI files mention "rows" in their path or import.
        expect(selected.at("path") == "src/billing.cpp" && selected.at("start_line") == 2 &&
               invoice.at("refinement_source_bytes") == same_terms.at("refinement_source_bytes") &&
               invoice.at("context").at("file_coverage").at("verified_files") == 4,
               "file routing aligns a passage without opening more files");
        const auto routed = reader->context_at_snapshot(binding, "Where does the depot delete duplicate parcels during shutdown?");
        const auto& file_status = routed.at("context").at("file_coverage");
        const auto& found = routed.at("results")[0].at("candidates");
        expect(file_status.at("verified_files") == 16 && file_status.at("more_matching_files") == true &&
               file_status.at("matching_files_complete") == false &&
               std::any_of(found.begin(), found.end(), [](const Json& c) { return c.at("path") == "src/zz_owner.cpp"; }),
               "concepts share a saturated file window without claiming complete coverage");
        const auto mapped = reader->context_at_snapshot(binding, "Where can customers request duplicate luggage receipts?");
        const auto& evidence = mapped.at("context").at("bodies");
        expect(std::any_of(evidence.begin(), evidence.end(), [](const Json& body) {
                   return body.at("path") == "desk/desk.cpp" && body.at("role") == "selected";
               }) && mapped.at("context").at("file_coverage").at("verified_files") == 16 &&
               mapped.at("context").at("file_coverage").at("more_matching_files") == true &&
               mapped.at("context").at("file_coverage").at("matching_files_complete") == false,
               "a verified guide can route to a file without a literal query term inside a saturated file limit");
        const auto projected = reader->context_at_snapshot(binding, "RoutedWitness").at("context");
        expect(projected.at("bodies")[0].at("path") == "private.custom" &&
               projected.at("bodies")[0].at("state") == "complete" &&
               projected.dump().find("RoutedConclusion") != std::string::npos &&
               projected.dump().find(secret) != std::string::npos,
               "file-first search preserves literal content");
        const auto batch = reader->context_at_snapshot(binding, "RoutedBatch").at("context");
        const auto fallback = reader->query_at_snapshot(binding, {"BrokenRouteMarker", "Quillmarimba", "BrokenRouteMarker"});
        const auto& candidates = fallback.at("results").at(0).at("candidates");
        expect(!candidates.empty() && candidates.front().at("path") == "batch/syntax.cpp" &&
               candidates.front().at("range_origin") == "bounded-text-fallback" &&
               candidates == fallback.at("results").at(2).at("candidates"),
               "repeated syntax errors must preserve fallback provenance and scores");
        f.write("batch/syntax.cpp", "int incomplete( { return StolenRouteMarker;\n");
        rejected([&] { reader->query_at_snapshot(binding, {"BrokenRouteMarker"}); }, "source-read-hash-mismatch");
        f.write("batch/syntax.cpp", broken);
        expect(batch.at("file_coverage").at("verified_files") == 2,
               "both files enter the temporary fragment index");
        const std::string edited_text = "export const preview = 'pineBridge in a new preview';\n";
        f.write("batch/preview.js", edited_text);
        rejected([&] { reader->context_at_snapshot(binding, "pineBridge"); }, "source-read-hash-mismatch");
        const auto partial = reader->selected_context_at_snapshot(binding, "pineBridge");
        expect(partial.at("changed_candidates_omitted") == 1 &&
               partial.at("context").at("bodies").size() == 1 &&
               partial.at("context").at("bodies").front().at("path") == "batch/owner.js" &&
               partial.at("context").at("collection_complete") == false &&
               partial.dump().find("batch/preview.js") == std::string::npos &&
               partial.dump().find("new preview") == std::string::npos &&
               partial.at("refinement_source_bytes") == owner_text.size() + edited_text.size(),
               "refresh lost a verified declaration, exposed an edit or refunded its read cost");
        rejected([&] { reader->selected_context_at_snapshot(binding, "pineBridge in batch/preview.js"); },
                 "source-read-hash-mismatch");
        rejected([&] { reader->context_at_snapshot(binding, "pineBridge"); }, "source-read-hash-mismatch");
        f.write("batch/preview.js", example_text);
        const auto stamp = fs::last_write_time(f.options.root / "batch/b.custom");
        f.write("batch/b.custom", "RoutedBatch edited\n");
        fs::last_write_time(f.options.root / "batch/b.custom", stamp);
        rejected([&] { reader->context_at_snapshot(binding, "RoutedBatch"); }, "source-read-hash-mismatch");
        rejected([&] { reader->selected_context_at_snapshot(binding, "RoutedBatch"); }, "source-read-hash-mismatch");
        // The first file has already been inserted. A failed second read
        // must not contaminate the next window, even when the row IDs recur.
        expect(reader->context_at_snapshot(binding, "Quillmarimba").at("context") == result.at("context"),
               "failed route left fragments in the next query");
        f.write("batch/b.custom", tail);
        expect(reader->context_at_snapshot(binding, "RoutedBatch").at("context") == batch &&
               reader->context_at_snapshot(binding, "RoutedWitness").at("context") == projected,
               "repeated routing must preserve the verified ranges and text");
        reader.reset();
        SourceDiscoveryIndex restored(binding, cache);
        check_native_definitions(restored, binding, true);
        expect(discovery_test::check_property_routes(f, restored, binding) == property,
               "restored file routing preserves property excerpts");
        discovery_test::check_action_routes(restored, binding);
        discovery_test::check_dispatch_routes(restored, binding);
        expect(restored.context_at_snapshot(binding, "shared UI controls for tables").at("context") == ui,
               "restored file routing preserves JSX declaration and site evidence");
        expect(restored.context_at_snapshot(binding, "RoutedWitness").at("context") == projected,
               "restored file vocabulary keeps safe evidence from protected files");
        const auto again = restored.query_at_snapshot(binding, {"Quillmarimba", "Routedquarantine", "QUILLMARIMBA",
                                                                "ЛИМОННИК", "creme"});
        expect(again.at("cache").at("status") == "restored" && !again.at("results")[1].at("candidates").empty() &&
               again.at("results")[0].at("candidates") == result.at("results")[0].at("candidates"),
               "file routing survives cache restore with identical locators");
        for (std::size_t i = 2; i < 5; ++i)
            expect(again.at("results")[i].at("candidates")[0].at("path") == "zz/final",
                   "routed search preserves Unicode case and accent matching");
    }
    fs::remove_all(f.options.root / "fillers");
    f.publish();
    expect(!fs::exists(routing) && !discover_source_candidates(f.options, {"Quillmarimba"}).contains("preparation_input"),
           "shrinking a project restores ordinary fragment ranking and removes the routing artifact");

    // Two neighboring physical lines cannot share a 1 KiB fallback window.
    // These files fit the byte budget and exceed the native fragment row limit.
    const std::string line = "// ordinary " + std::string(548, 'x') + "\n";
    std::string dense;
    for (int i = 0; i < 1900; ++i) dense += line;
    for (int i = 0; i < 35; ++i) f.write("fillers/dense" + std::to_string(i) + ".js", dense);
    // Distinct spellings in the vocabulary collapse into one FTS term.
    // They occupy over 65 matched 8 KiB rows in a single file. Other
    // matching owners must still be found beyond the resident prefix.
    std::string spellings;
    for (unsigned i = 0; i < 32768; ++i) {
        std::string word = "orchardvocabulary";
        for (unsigned bit = 0; bit < 15; ++bit)
            if (i & (1U << bit)) word[bit] = static_cast<char>(word[bit] - 'a' + 'A');
        spellings += word + '\n';
    }
    f.write("rows/owner.custom", spellings);
    for (int i = 0; i < 16; ++i)
        f.write("rows/other" + std::to_string(i) + ".custom", "orchardvocabulary\n");
    f.publish();
    const auto row_limited = discover_source_candidates(f.options, {"Quillmarimba"});
    expect(row_limited.at("selected_source_bytes").get<std::size_t>() < kSourceIndexBytes &&
           row_limited.at("results")[0].at("candidates")[0].at("path") == "zz/final",
           "actual fragment count routes a byte-bounded project without losing its final source");
    SourceDiscoveryIndex split(f.options);
    const auto matches = split.query(f.options, {"orchardvocabulary", "Quillmarimba", "orchardvocabulary"});
    const auto& first = matches.at("results").at(0);
    const auto& repeat = matches.at("results").at(2);
    expect(first.at("file_coverage").at("verified_files") == 16 &&
           first.at("file_coverage").at("more_matching_files") == true &&
           first.at("file_coverage").at("matching_files_complete") == false &&
           first.at("file_coverage") == repeat.at("file_coverage") &&
           first.at("candidates") == repeat.at("candidates"),
           "multiple vocabulary rows per file lost the continuation or changed its ordering");
}

void compound_identifier_checks(const fs::path& parent) {
    Fixture f(parent);
    std::string summary = "// ";
    for (int i = 0; i < 14; ++i) summary += "Queued work is summarized in the dashboard at the end of each shift. ";
    f.write("src/dispatch.cpp", summary + R"(
// Shipment processing.
struct Entry { int worker_epoch; int owner_id; int parcel_id; };
bool retry(const Entry& entry, const Entry& expected) {
    return entry.worker_epoch == expected.worker_epoch &&
           entry.owner_id == expected.owner_id &&
           entry.parcel_id == expected.parcel_id;
}
)");
    for (int i = 0; i < 12; ++i)
        f.write("src/report" + std::to_string(i) + ".cpp",
                "// Retry shipment check report: worker example epoch owner example id parcel example id.\n"
                "int report() { return 0; }\n");
    f.publish();
    SourceDiscoveryIndex index(f.options);
    for (const auto* query : {
        "Where does the shipment retry check worker_epoch, owner_id, and parcel_id?",
        "Which predicate compares worker_epoch, owner_id and parcel_id before a retry?"
    }) {
        const auto result = index.context(f.options, query);
        const auto& first = result.at("context").at("bodies").at(0);
        expect(first.at("path") == "src/dispatch.cpp" &&
               first.at("text").get<std::string>().find("entry.worker_epoch == expected.worker_epoch") != std::string::npos &&
               first.at("text").get<std::string>().find("entry.parcel_id == expected.parcel_id") != std::string::npos,
               "compound identifiers locate the predicate, not a report listing the component words");
    }
}

void compound_hint_checks(const fs::path& parent) {
    Fixture f(parent);
    f.write("src/math.cpp", "int compute_cart_totals(int price) { return price * 2; }\n"
                            "int update_user_limits() { return 2; }\nint clear_user_limits() { return 3; }\n");
    f.publish();
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    std::map<std::string, std::string> sources{{"src/math.cpp", ""}};
    SourceTerminology terms;
    terms.build(db.get(), f.options, sources);
    const auto hint = [&](std::string_view q) {
        return terms.name_hints(SourcePassageQuery(db.get(), q, true, false)).compound;
    };
    const auto owner = hint("How are totals of each cart calculated?");
    expect(owner && owner->name == "compute_cart_totals", "nearby reversed concepts support a declaration hint");
    expect(!hint("Where are user limits stored?"), "tied names cannot establish a unique hint");
    expect(!hint("Where are cart totals tested?"), "explicit test questions do not nominate implementation hints");
    expect(!hint("How are totals reported before clearing pending cart entries?"), "distant reversed words are insufficient");
}

void call_owner_checks(const fs::path& parent) {
    using Match = CallOwners::Match;
    const std::array<std::string, 9> paths{"src/Desk.java", "src/pick.ts", "src/scan.cpp", "a", "b", "c", "d", "e", "f"};
    const std::array<std::string, 3> code{
        "class Desk {\n int load(){return check();}\n int check(){return 0;}\n}\n",
        "class Gate {\n open(){return this.check();}\n check(){return 1;}\n}\n",
        "namespace yard {\nstatic int fee(){return 3;}\nint ship(){return fee();}\n}\n"};
    const std::array<std::string, 3> requests{
        "Trace Desk.load to Desk.check", "Trace Gate.open to Gate.check", "Trace yard::ship to yard::fee"};
    Fixture fixture(parent);
    fixture.options.profile.source_fact_extensions.insert(fixture.options.profile.source_fact_extensions.end(),
                                                          {".java", ".ts"});
    std::map<std::string, std::string> inventory;
    for (std::size_t i = 0; i < code.size(); ++i) {
        fixture.write(paths[i], code[i]);
        inventory.emplace(paths[i], fnv1a64(code[i]));
    }
    fixture.publish();
    auto options = fixture.options;
    options.generated_snapshot = GeneratedSnapshot::load(options);
    SourceContextCache cache;
    const auto ask = [&](const std::string& question, SourceContextCache* reader) {
        const auto request = call_path_request(question);
        expect(request.has_value(), "expected a qualified call path question");
        return collect_source_context(options, options.generated_snapshot->id(), Json::array(), inventory,
            std::nullopt, question, SourceContextScope::with_relations, nullptr,
            QuestionIntent::lookup, nullptr, &*request, reader);
    };
    for (std::size_t i = 0; i < code.size(); ++i) {
        const auto expected = ask(requests[i], nullptr);
        expect(expected.at("call_path").at("status") == "observed" && ask(requests[i], &cache) == expected &&
               ask(requests[i], &cache) == expected, "warm and cold call paths must match in every field");
        const auto from = call_path_request(requests[i])->from.symbol;
        const auto local = from.substr(from.find_last_of(".:") + 1);
        const auto& key = inventory.find(paths[i])->first;
        expect(cache.owners.lookup(key, i == 2 ? 3 : 2, local, from) == Match::yes &&
               cache.owners.lookup(key, i == 2 ? 3 : 2, local, "Other." + local) == Match::no &&
               cache.owners.lookup(paths[i], 2, local, from) == Match::miss, "retain only the exact inventory identity");
        const auto wrong = "Trace Wrong." + local + " to " + call_path_request(requests[i])->to.symbol;
        expect(ask(wrong, &cache) == ask(wrong, nullptr) &&
               ask(wrong, &cache).at("call_path").at("status") == "not-observed",
               "a hot declaration cannot prove a namesake");
        const auto file = options.root / paths[i];
        const auto stamp = fs::last_write_time(file);
        auto changed = code[i];
        changed.at(changed.find("return")) = 'x';
        fixture.write(paths[i], changed);
        fs::last_write_time(file, stamp);
        rejected([&] { ask(requests[i], &cache); }, "source-read-hash-mismatch");
        fixture.write(paths[i], code[i]);
    }

    const auto duplicate = inspect_source_syntax("class A { run(){} } class B { run(){} }\n", "same.ts");
    CallOwners owners;
    owners.remember(paths[0], duplicate);
    expect(owners.lookup(paths[0], 1, "run", "A.run") == Match::ambiguous,
           "exact owner spelling must not resolve a duplicate line");
    const auto intact = inspect_source_syntax(code[1], paths[1]);
    for (std::size_t n = 1; n < paths.size(); ++n) owners.remember(paths[n], intact);
    expect(owners.lookup(paths.front(), 1, "run", "A.run") == Match::miss &&
           owners.lookup(paths.back(), 3, "check", "Gate.check") == Match::yes, "oldest owner directory evicted");
    for (const auto width : {4, 80}) {
        SyntaxFacts overflow;
        overflow.complete = true;
        overflow.language = "ts";
        for (int i = 0; i < (width == 4 ? 129 : 40); ++i)
            overflow.declarations.push_back({"call", "method", false, i+1, i+1, i+1, 0, {},
                                              std::string(width, 'a') + ".call"});
        owners.remember(paths.front(), overflow);
        expect(owners.lookup(paths.front(), 1, "call", "aaaa.call") == Match::miss &&
               owners.lookup(paths[1], 2, "open", "Gate.open") == Match::yes,
               "neither a row nor a name overflow can retain a prefix or displace a complete directory");
    }
}

void call_path_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("rates.h", "namespace fees { int rate(int amount); }\n");
    f.write("rates.cpp", "#include \"rates.h\"\nnamespace fees { int rate(int amount) { return amount + 5; } }\n");
    f.write("invoice.cpp", R"cpp(#include "rates.h"
namespace fees {
int apply(int x) { return rate(x); }
int checkout() {
    const auto price = [&](int x = {}) { return apply(x); };
    return price(7);
}
int hidden(int (*apply)(int)) { return apply(4); }
int redirected(int (*external)(int)) {
    const auto relay = [](int x) { return apply(x); };
    { auto relay = external; return relay(7); }
}
int preview() { return 0; }
int preview(int x) { return x; }
int ambiguous() { return preview(); }
}
namespace foreign { int unrelated() { return rate(1); } }
int qualified() { return fees::apply(5); }
)cpp");
    f.write("unrelated.cpp", "namespace fees { int noHeader() { return rate(6); } }\n");
    f.write("route.ts", "function endRoute() {}\nfunction middle() { endRoute() }\n"
                        "function startRoute() { middle(); endRoute() }\nfunction pass() { register(endRoute) }\n");
    f.write("deep.cpp", "int tail(){return 0;}\nint fourth(){return tail();}\nint third(){return fourth();}\n"
                        "int second(){return third();}\nint first(){return second();}\nint over(){return first();}\n");
    f.write("large.cpp", "int wide(){return 0;}\nint enter(){return wide();" + std::string(520, ' ') + "}\n");
    f.write("one.cpp", "static int single(){return 0;}\nint forked(){return single();}\n");
    f.write("two.cpp", "static int single(){return 0;}\nint forked(){return single();}\n");
    f.write("colliding.h", "namespace a {int same();}\nnamespace b {int same();}\n");
    f.write("colliding.cpp", "#include \"colliding.h\"\n"
                            "namespace a {int same(){return 1;}} namespace b {int same(){return 2;}}\n");
    f.write("caller.cpp", "#include \"colliding.h\"\nint separate(){return a::same();}\n");
    std::string fan_in = "int popular(){return 0;}\n";
    for (unsigned i = 0; i < 620; ++i) fan_in += "int client" + std::to_string(i) + "(){return popular();}\n";
    f.write("popular.cpp", fan_in);
    f.publish();
    auto bound = f.options;
    bound.generated_snapshot = GeneratedSnapshot::load(bound);
    SourceDiscoveryIndex index(bound);
    const auto ask = [&](const char* question) { return index.context_at_snapshot(bound, question).at("context"); };
    const auto answer = ask("How does checkout reach rate?");
    const auto& trace = answer.at("call_path");
    expect(trace.at("status") == "observed" && trace.at("runtime_reachability_proven") == false &&
           trace.at("steps").size() == 3 && trace.at("steps")[0].at("callee") == "price" &&
           trace.at("steps")[1].at("caller") == "price" && trace.at("steps")[2].at("caller") == "apply" &&
           answer.at("bodies").size() == 4 && answer.at("bodies").back().at("path") == "rates.cpp" &&
           answer.at("bodies").front().at("text").get<std::string>().find("price(7)") != std::string::npos,
           "static path binds local lambda, call line and header-backed definition");
    expect(ask("Trace qualified to rate").at("call_path").at("steps").size() == 2,
           "explicit namespace selects its own definition");
    const auto exact = index.context_at_snapshot(bound,
        "How does fees::checkout in invoice.cpp:4 reach fees::rate in rates.cpp?");
    expect(exact.at("context").at("call_path").at("status") == "observed" &&
           exact.at("context").at("call_path").at("steps").size() == 3 &&
           exact.at("results").at(0).at("candidates").empty(),
           ("qualified exact path bypasses lexical selection: " + exact.at("context").at("call_path").dump()).c_str());
    for (const auto* query : {"Trace fees::checkout in invoice.cpp:3 to fees::rate in rates.cpp",
                             "Trace checkout to foreign::rate in rates.cpp"})
        expect(ask(query).at("call_path").at("status") == "not-observed", query);
    const auto popular = ask("Trace client618 to popular").at("call_path");
    expect(popular.at("status") == "observed" && popular.at("steps").size() == 1,
           "many callers of one declaration do not exhaust endpoint resolution");
    expect(ask("Trace startRoute to endRoute").at("call_path").at("steps").size() == 1,
           "breadth-first search prefers a direct call");
    for (const auto* query : {"Trace hidden to apply", "Trace unrelated to rate", "Trace noHeader to rate",
                              "Trace ambiguous to preview", "Trace pass to endRoute", "Trace rate to checkout",
                              "Trace redirected to relay"})
        expect(ask(query).at("call_path").at("status") == "not-observed", query);
    const auto collision = ask("Trace forked to single").at("call_path");
    expect(collision.at("status") == "ambiguous" && collision.at("examples").size() == 2 &&
           collision.at("from_candidates").size() == 2 && collision.at("to_candidates").size() == 2 &&
           !collision.contains("steps"), "homonymous endpoints are not a path");
    const auto scoped = ask("Trace forked in two.cpp:2 to single in two.cpp:1").at("call_path");
    expect(scoped.at("status") == "observed" && scoped.at("steps").size() == 1,
           "exact paths and declaration lines select a single pair");
    expect(ask("Trace forked in two.cpp to single in one.cpp").at("call_path").at("status") == "not-observed",
           "homonyms in separate files do not create a route");
    expect(ask("Trace separate to a::same in colliding.cpp").at("call_path").at("status") == "not-observed",
           "same-spelling C++ declarations on one physical line have no distinct graph address");
    expect(ask("Trace over to tail").at("call_path").at("status") == "limited",
           "a chain beyond four hops cannot prove absence");
    const auto wide = ask("Trace enter to wide");
    expect(wide.at("call_path").at("status") == "evidence-unavailable" &&
           !wide.at("call_path").contains("steps") && !wide.at("bodies").empty(),
           "a rejected call line leaves the lexical response intact");
    expect(!index.selected_context_at_snapshot(bound, "Trace checkout to rate").at("context").contains("call_path"),
           "selected-only requests cannot traverse a prior graph");
    expect(!ask("How does checkout not reach rate?").contains("call_path"), "negation is not a path request");
    expect(!call_path_request("Trace checkout in ./ to rate"),
           "a directory qualifier must not turn into an unqualified endpoint");
}

void managed_member_paths(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.options.profile.source_fact_extractors = {"language", "retool"};
    f.write("Planner.java", R"(class Planner {
  int apply(int value) { return value; }
  int entry(int value) { return apply(value); }
  java.util.function.IntSupplier defer(int value) { return () -> apply(value); }
  int overloaded(int value) { return value; }
  int overloaded(String value) { return value.length(); }
  int pick(int value) { return overloaded(value); }
  int later() { return 1; }
  java.util.function.IntSupplier schedule() { return () -> later(); }
})");
    f.write("Entry.cs", R"(using Example.Contracts;
namespace Example;
public sealed partial class Entry {
  private readonly Worker worker;
  private readonly IStore store;
  public int Run(int value) { return Normalize(value); }
  public int Dispatch(int value) { return Apply(value); }
  private int Normalize(int value) { return worker.Clamp(value); }
  public int Save(int value) { return this.store.Save(value); }
  public int Unclear(int value) { return Overloaded(value); }
  private int Overloaded(int value) { return value; }
  private int Overloaded(string value) { return value.Length; }
  public int Shadow(int value) { var worker = Other(); return worker.Clamp(value); }
})");
    f.write("Entry.Part.cs", "namespace Example; public sealed partial class Entry { private int Apply(int value) { return value; } }\n");
    f.write("Worker.cs", "namespace Example { public sealed class Worker { public int Clamp(int value) { return value; } } }\n");
    f.write("Contracts.cs", "namespace Example.Contracts; public interface IStore { int Save(int value, int flags = 0); }\n");
    f.write("Implementation.cs", "using Example.Contracts; namespace Example; class Store : IStore { public int Save(int value, int flags = 0) { return value; } }\n");
    f.write("StoreClient.cs", "using Example.Contracts; namespace Example; class Client { int Submit(IStore store) { return store.Save(1, 0); } }\n");
    f.write("Adjacent.cs", "class Left { int Start() { return Hop(); } int Hop() { return 1; } } "
                           "class Right { int Hop() { return End(); } int End() { return 2; } }\n");
    f.write("Adjacent.java", "class Left { int start() { return hop(); } int hop() { return 1; } } "
                             "class Right { int hop() { return end(); } int end() { return 2; } }\n");
    f.write("Shadow.cs", R"(namespace Example;
class Shadow {
  Worker worker;
  void Each(Other[] items) { foreach (var worker in items) worker.Clamp(1); }
  void Match(object item) { if (item is Other worker) worker.Clamp(1); }
  void Output() { if (TryGet(out var worker)) worker.Clamp(1); }
  void Lambda() { Register(worker => worker.Clamp(1)); }
  void Explicit() { Register(worker => this.worker.Clamp(1)); }
}
)");
    f.write("PublicApi.java", "package lib; public class PublicApi { public void send(int n) {} }\n");
    f.write("External.java", "import lib.PublicApi; class External {\n"
        " void run(PublicApi api) { api.send(1); }\n"
        " void stale(PublicApi api) { api.send(); }\n}\n");
    f.write("Conditional.cs", R"(namespace Example;
class Conditional {
  int Entry(string value) { return Select(value); }
  int Select(object value) { return 0; }
#if FIXTURE
  int Select(string value) { return 1; }
#endif
}
class Equality {
  bool Compare(object value) { return Equals(value); }
  bool Equals(Equality value) { return true; }
}
)");
    f.write("resources/Demo/resource.json", R"({"uuid":"synthetic-resource"})");
    f.write("apps/Example/queries.rsx", R"(<SqlQueryUnified id="load" resourceName="synthetic-resource" />
<SqlQueryUnified id="dynamic" resourceName={selectedResource.value} resourceDisplayName="Demo" />
)");
    f.write("workflows/Main/Commented.yml", "# Workflow block\nid: Commented\nblockData:\n"
            "  uuid: fixture-commented\n  incomingPorts:\n    - blockId: fixture-start\n");
    for (const auto* scope : {"Main", "Other"}) {
        const std::string base = "workflows/" + std::string(scope) + "/";
        f.write(base + "workflow.yml", "name: Fixture\n");
        f.write(base + "Start.yml", "id: Start\nblockData:\n  uuid: fixture-start\n");
        f.write(base + "Middle.yml", "id: Middle\nblockData:\n  uuid: fixture-middle\n"
            "  incomingPorts:\n    - portId: fixture-port\n      blockId: fixture-start\n");
        f.write(base + "End.yml", "id: End\nresourceName: synthetic-resource\nresourceDisplayName: Demo\n"
            "blockData:\n  uuid: fixture-end\n  incomingPorts:\n    - blockId: fixture-middle\n"
            "  unrelated:\n    blockId: fixture-start\n");
    }
    f.publish();
    auto bound = f.options;
    bound.generated_snapshot = GeneratedSnapshot::load(bound);
    SourceDiscoveryIndex index(bound);
    const auto trace = [&](const char* query) {
        return index.context_at_snapshot(bound, query).at("context").at("call_path");
    };
    expect(trace("Trace Planner.entry in Planner.java to Planner.apply in Planner.java").at("status") == "observed" &&
           trace("Trace Planner.defer in Planner.java to Planner.apply in Planner.java").at("status") == "not-observed" &&
           trace("Trace Planner.pick in Planner.java to Planner.overloaded in Planner.java:5").at("status") == "not-observed",
           "Java trace must distinguish deferred calls and avoid selecting overloads by name");
    const auto path = trace("Trace Entry.Run in Entry.cs to Worker.Clamp in Worker.cs");
    expect(path.at("status") == "observed" && path.at("steps").size() == 2 &&
           path.at("steps").at(1).at("call_resolution") == "declared-receiver",
           ("C# ordinary and declared receiver trace: " + path.dump()).c_str());
    expect(trace("Trace Entry.Dispatch in Entry.cs to Entry.Apply in Entry.Part.cs").at("status") == "observed" &&
           trace("Trace Entry.Shadow in Entry.cs to Worker.Clamp in Worker.cs").at("status") == "not-observed" &&
           trace("Trace Entry.Unclear in Entry.cs to Entry.Overloaded in Entry.cs:11").at("status") == "not-observed" &&
           trace("Trace Entry.Save in Entry.cs to IStore.Save in Contracts.cs").at("status") == "not-observed",
           "partial type, shadowing, overloads and unmatched optional argument calls");
    expect(trace("Trace Client.Submit in StoreClient.cs to IStore.Save in Contracts.cs").at("status") == "observed" &&
           trace("Trace Client.Submit in StoreClient.cs to Store.Save in Implementation.cs").at("status") == "not-observed",
           "an interface call targets the declared method, with implementations separate");
    expect(trace("Trace Conditional.Entry in Conditional.cs to Conditional.Select in Conditional.cs:4").at("status") == "not-observed" &&
           trace("Trace Equality.Compare in Conditional.cs to Equality.Equals in Conditional.cs").at("status") == "not-observed",
           "conditional and implicit Object overloads must not become exact C# paths");
    for (const auto* question : {"Trace Start in Adjacent.cs to End in Adjacent.cs",
                                "Trace start in Adjacent.java to end in Adjacent.java",
                                "Trace External.stale in External.java to PublicApi.send in PublicApi.java"})
        expect(trace(question).at("status") != "observed", question);
    expect(trace("Trace External.run in External.java to PublicApi.send in PublicApi.java").at("status") == "observed",
           "an imported Java call with matching arity still resolves");
    RetrievalSession session(bound.generated_snapshot, true);
    const auto context = session.inspect("Planner.java", "Planner.apply", "", {{"view", "context"}}).at("analysis");
    expect(context.at("direct_sites") == 1 && context.at("deferred_sites") == 1 &&
           context.at("items").back().at("source_symbol") == "defer",
           "Java lambda evidence retains its exact lexical owner");
    const auto later = session.inspect("Planner.java", "Planner.later", "", {{"view", "context"}}).at("analysis");
    expect(later.at("direct_sites") == 0 && later.at("deferred_sites") == 1 &&
           later.at("incoming_coverage") == "observed-static-sites",
           "a method used only inside a lambda still has incoming evidence");
    const auto graph = reader_source_graph(bound);
    int explicit_sites = 0;
    for (const auto& edge : graph->links) {
        if (edge.path != "Shadow.cs" || edge.target != "Clamp" || edge.status != "resolved") continue;
        expect(edge.kind == "source-deferred-call" && edge.source_symbol == "Explicit",
               "a local or lambda parameter shadowing a field cannot inherit the field type");
        ++explicit_sites;
    }
    expect(explicit_sites == 1, "an explicit this receiver remains accessible inside a lambda");
    const auto deferred = session.inspect("Worker.cs", "Worker.Clamp", "", {{"view", "context"}}).at("analysis");
    expect(deferred.at("direct_sites") == 1 && deferred.at("deferred_sites") == 1,
           "shadowed receivers cannot affect the declared member's direct or deferred site counts");
    const auto connected = [&](std::string_view from, std::string_view kind, std::string_view to) {
        return std::count_if(graph->links.begin(), graph->links.end(), [&](const GraphLink& edge) {
            return edge.path == from && edge.kind == kind && edge.status == "resolved" && edge.resolved_path == to;
        });
    };
    expect(connected("Implementation.cs", "source-implements", "Contracts.cs") == 1,
           "explicit interface implementation is indexed independently of method dispatch");
    expect(connected("apps/Example/queries.rsx", "source-resource-binding", "resources/Demo/resource.json") == 1,
           "only a literal RSX resource identifier can establish a resource binding");
    expect(connected("workflows/Main/Commented.yml", "source-workflow-predecessor", "workflows/Main/Start.yml") == 1,
           "a leading YAML comment must not hide the workflow document");
    expect(connected("workflows/Main/End.yml", "source-workflow-predecessor", "workflows/Main/Middle.yml") == 1 &&
           connected("workflows/Main/Middle.yml", "source-workflow-predecessor", "workflows/Main/Start.yml") == 1 &&
           connected("workflows/Main/End.yml", "source-workflow-predecessor", "workflows/Main/Start.yml") == 0 &&
           connected("workflows/Main/End.yml", "source-workflow-predecessor", "workflows/Other/Middle.yml") == 0 &&
           connected("workflows/Main/End.yml", "source-resource-binding", "resources/Demo/resource.json") == 1,
           "workflow traversal follows declared incoming ports and unique resource identities within their scopes");

    IncrementalSources prior([](const std::string& data) { return fnv1a64(data); });
    (void)generate_outputs(f.options.profile, f.options.root, nullptr, &prior);
    f.write("workflows/Main/Duplicate.yml", "id: Duplicate\nblockData:\n  uuid: fixture-middle\n");
    f.write("resources/Alias/resource.json", R"({"uuid":"synthetic-resource"})");
    f.write("OtherWorker.cs", "namespace Example; class Worker { }\n");
    IncrementalSources next([](const std::string& data) { return fnv1a64(data); });
    next.previous = std::move(prior.next);
    const auto dirty = generate_outputs(f.options.profile, f.options.root, nullptr, &next);
    expect(next.reused() >= 8 && dirty.files == generate_outputs(f.options.profile, f.options.root).files,
           "cached typed bindings re-resolve against newly ambiguous workflow, resource and C# type identities");
    const auto& links = dirty.files.at((kGeneratedDir / "links.jsonl").generic_string());
    int ambiguous_links = 0;
    for (const auto& line : split_lines(links)) {
        if (line.empty()) continue;
        const auto row = parse_link_row(line);
        if (row.path == "workflows/Main/End.yml" &&
            (row.kind == "source-workflow-predecessor" || row.kind == "source-resource-binding")) {
            expect(row.status == "ambiguous" && row.resolved_path.empty(),
                   "a reused relation must not choose between duplicate Retool identities");
            ++ambiguous_links;
        }
        expect(row.path != "Entry.cs" || row.target != "Clamp" || row.status != "resolved",
               "a reused receiver must not select a method from an ambiguous C# type");
    }
    expect(ambiguous_links == 2, "both duplicated Retool identities must surface as ambiguous");
}

void c_call_path_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("native.h", "#ifndef NATIVE_H\n#define NATIVE_H\nint native_apply(int input);\n#endif\n");
    f.write("native.c", "#include \"native.h\"\nstatic int adjust(int x) {return x+1;}\n"
                       "int native_apply(int x) {return adjust(x);}\n");
    f.write("runner.c", "#include \"native.h\"\nint native_run(void) {return native_apply(1);}\n"
                       "int redirect(int (*native_apply)(int)) {return native_apply(2);}\n");
    f.write("other.c", "int adjust(int x) {return x-1;}\n"
                      "int unbound(void) {return native_apply(1);}\n");
    f.write("macro.h", "#define native_apply(x) x\n");
    f.write("macro_user.c", "#include \"native.h\"\n#include \"macro.h\"\n"
                           "int expanded(void) {return native_apply(4);}\n");
    f.write("conditional.c", "#include \"native.h\"\n#if FEATURE\n"
                            "int switched(void) {return native_apply(3);}\n#endif\n");
    IncrementalSources::Files previous;
    const auto check = [&](bool cross_file) {
        IncrementalSources delta([](const std::string& data) { return fnv1a64(data); });
        const bool reused = !previous.empty();
        delta.previous = std::move(previous);
        const auto fast = generate_outputs(f.options.profile, f.options.root, nullptr, &delta);
        expect(fast.files == generate_outputs(f.options.profile, f.options.root).files,
               "C graph from reused files matches full generation after a header change");
        const auto has_payload = [&](const char* file, const char* key) {
            for (const auto& line : split_lines(fast.files.at((kGeneratedDir / file).generic_string())))
                if (!line.empty() && Json::parse(line).contains(key)) return true;
            return false;
        };
        expect(has_payload("facts.jsonl", "f1") && has_payload("links.jsonl", "l1"),
               "automatic C projects must publish compact facts and resolved relations");
        if (reused) expect(delta.reused() >= 5, "C recompares declarations with reused translation units");
        previous = std::move(delta.next);
        f.publish();
        auto bound = f.options;
        bound.generated_snapshot = GeneratedSnapshot::load(bound);
        SourceDiscoveryIndex index(bound);
        RetrievalSession session(bound.generated_snapshot, true);
        expect(session.inspect("runner.c", "native_run").at("relations").at("impact").at("coverage") ==
               "no-indexed-sites", "C functions without callers still have a supported relation inventory");
        const auto ask = [&](const char* question) {
            return index.context_at_snapshot(bound, question).at("context").at("call_path");
        };
        const auto trace = ask("Trace native_run in runner.c to adjust in native.c:2");
        if (cross_file) {
            expect(trace.at("status") == "observed" && trace.at("steps").size() == 2 &&
                   trace.at("steps").at(0).at("callee") == "native_apply",
                   "C common header and translation-unit static linkage");
        } else expect(trace.at("status") == "not-observed", "C prototype spelling must match the definition");
        for (const auto* question : {"Trace redirect to native_apply", "Trace unbound to native_apply",
             "Trace expanded to native_apply", "Trace switched to native_apply", "Trace native_apply to adjust in other.c"})
            expect(ask(question).at("status") == "not-observed", question);
    };
    check(true);
    f.write("native.h", "int native_apply(double input);\n");
    check(false);
    f.write("native.h", "long native_apply(int input);\n");
    check(false);
}

void call_vertex_checks(const fs::path& parent) {
    Fixture f(parent);
    std::string source, calls;
    for (unsigned i = 0; i <= CallPath::max_probes; ++i) {
        const auto name = "leaf" + std::to_string(i);
        source += "void " + name + "() {}\n";
        calls += name + "();\n";
    }
    f.write("src/branches.cpp", source + "void sweep() {\n" + calls + "}\n");
    f.publish();
    auto graph = load_source_graph(f.options);
    const auto trace = [&](unsigned i) {
        return static_call_path(graph, call_path_request("Trace sweep to leaf" + std::to_string(i)).value());
    };
    const auto last = trace(CallPath::max_probes - 1);
    expect(last.status == "observed" && last.edges.size() == 1 &&
           last.edges.front()->target == "leaf" + std::to_string(CallPath::max_probes - 1),
           "the final allowed edge must still reach a terminal vertex");
    expect(trace(CallPath::max_probes).status == "limited" && trace(0).status == "observed",
           "a full traversal must stop at its probe bound without leaking visited IDs");
    for (std::size_t v = 0; v + 1 < graph.call_offsets.size(); ++v)
        for (auto j = graph.call_offsets[v]; j < graph.call_offsets[v + 1]; ++j) {
            const auto& edge = graph.links.at(graph.calls_by_owner.at(j));
            expect(edge.owner == v && edge.destination + std::size_t{1} < graph.call_offsets.size(),
                   "a call row escaped its snapshot-local vertex range");
        }
}

void cpp_default_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    const std::string source =
        "struct Options { Options(int mode = {}) {} };\n"
        "int rate() { return 1; }\n"
        "int charge() { return rate(); }\n"
        "int dispatch() {\n"
        "  struct Local { Local(int flags = {}) {} };\n"
        "  return charge();\n}\n";
    f.write("billing.cpp", source +
        "int option() { return 1; }\nint option(int flags = {}) { return flags; }\n");
    f.publish();
    auto bound = f.options;
    bound.generated_snapshot = GeneratedSnapshot::load(bound);
    const auto graph = reader_source_graph(bound);
    const auto path = static_call_path(*graph, call_path_request("Trace dispatch to rate").value());
    expect(path.status == "observed" && path.edges.size() == 2 && path.edges[0]->line == 6 &&
           path.edges[1]->line == 3, "empty parameter defaults in skipped C++ scopes hid independent calls");
    RetrievalSession session(bound.generated_snapshot, true);
    const auto info = session.inspect("billing.cpp", "charge", "", {{"view", "context"}}).at("analysis");
    expect(info.at("direct_sites") == 1 && info.at("outgoing_sites") == 1,
           "inspection lost a C++ declaration next to an empty default");
    const auto overloaded = session.inspect("billing.cpp", "option", "", {{"view", "context"}}).at("analysis");
    expect(overloaded.at("gaps").dump().find("ambiguous-declaration") != std::string::npos &&
           !overloaded.contains("direct_sites"), "a hidden overload must not turn into a unique declaration");
    const auto syntax = inspect_source_syntax(source, "billing.cpp");
    CallOwners owners;
    const std::string billing = "billing.cpp", broken_path = "broken.cpp";
    owners.remember(billing, syntax);
    expect(owners.lookup(billing, 3, "charge", "charge") == CallOwners::Match::yes,
           "the independently completed C++ inventory survives an empty default");
    expect(syntax.complete || (syntax.error_nodes && info.at("gaps").dump().find("incomplete-syntax") != std::string::npos),
           "known parser recovery must remain visible");
    for (const auto* broken : {"struct Broken { void bad( ; };\n", "int rate( { return 2; }\n"}) {
        const auto invalid = inspect_source_syntax(source + broken, "billing.cpp");
        expect(!invalid.complete && invalid.cpp.empty(), "a real parse error must reject recovered C++ calls");
        owners.remember(broken_path, invalid);
        expect(owners.lookup(broken_path, 3, "charge", "charge") == CallOwners::Match::miss,
               "invalid C++ has no directory");
    }
}

void native_header_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    const auto module = [&](const std::string& name, const std::string& body) {
        f.write("modules/" + name + "/" + name + ".Build.cs",
                "using UnrealBuildTool; public class " + name + " : ModuleRules { public " + name +
                "(ReadOnlyTargetRules target) : base(target) {\n" + body + "\n} }\n");
    };
    for (const auto* name : {"Paint", "Theme", "Detail", "Unused"}) module(name, "");
    f.write("modules/Paint/Public/Brush.h", "struct Brush {};\n");
    f.write("modules/Theme/Public/Brush.h", "struct Other {};\n");
    f.write("modules/Unused/Public/Ghost.h", "struct Ghost {};\n");
    f.write("modules/Detail/Public/UI/Color.h", "struct Color {};\n");
    f.write("modules/Paint/Private/Hidden.h", "struct Hidden {};\n");
    f.write("modules/Canvas/Public/Canvas.h", "struct Canvas {};\n");
    const std::string file = "modules/Canvas/Private/Draw.cpp";
    f.write(file, "#include \"Canvas.h\"\n#include \"Brush.h\"\n#include \"Hidden.h\"\n"
                  "#include \"UI/Color.h\"\n#include \"Ghost.h\"\n");
    const std::string common =
        "PrivateDependencyModuleNames.AddRange(new string[] { \"Detail\", });\n"
        "if (target.bBuildEditor) PublicDependencyModuleNames.Add(\"Unused\");\n"
        "// PublicDependencyModuleNames.Add(\"Theme\");\n"
        "string s = \"PrivateDependencyModuleNames.Add(\\\"Unused\\\");\";\n";
    const std::string paint = "PublicDependencyModuleNames.Add(\"Paint\");\n";
    module("Canvas", common + paint);
    f.write("cm/src/main.cpp", "#include <UI/Widget.hpp>\n#include \"Wrong.h\"\n");
    f.write("cm/other.cpp", "#include \"UI/Widget.hpp\"\n");
    f.write("cm/api/UI/Widget.hpp", "struct Widget {};\n");
    f.write("cm/extra/Wrong.h", "struct Wrong {};\n");
    const std::string cmake = "add_executable(view src/main.cpp)\nadd_library(other other.cpp)\n"
        "target_include_directories(other PRIVATE extra)\n"
        "target_include_directories(view INTERFACE extra)\n"
        "if(USE_EXTRA)\ntarget_include_directories(view PRIVATE extra)\nendif()\n";
    f.write("cm/CMakeLists.txt", cmake + "target_include_directories(view\n PRIVATE api)\n");
    IncrementalSources::Files previous;
    std::string environment;
    const auto check = [&](bool brush, bool widget) {
        IncrementalSources delta([](const std::string& data) { return fnv1a64(data); });
        const bool reuse = !previous.empty();
        delta.previous = std::move(previous);
        delta.prior_environment = environment;
        const auto updated = generate_outputs(f.options.profile, f.options.root, nullptr, &delta);
        const auto clean = generate_outputs(f.options.profile, f.options.root);
        expect(updated.files == clean.files, "native build declaration change disagrees with clean generation");
        if (reuse) expect(delta.reused() >= 6, "unchanged native facts should be reusable");
        previous = std::move(delta.next);
        environment = delta.binding_environment;
        f.publish();
        const auto graph = load_source_graph(f.options);
        std::map<int, std::string> actual, expected{{1,"modules/Canvas/Public/Canvas.h"},{4,"modules/Detail/Public/UI/Color.h"}};
        if (brush) expected.emplace(2, "modules/Paint/Public/Brush.h");
        if (widget) expected.emplace(11, "cm/api/UI/Widget.hpp");
        for (const auto& link : graph.links) {
            if (link.kind != "source-include" || link.status != "resolved") continue;
            const int key = (link.path == file ? 0 : link.path == "cm/src/main.cpp" ? 10 : 20) + link.line;
            expect(actual.emplace(key, link.resolved_path).second, "ambiguous native include emitted twice");
        }
        expect(actual == expected, "only explicit native include roots with unique accessible headers may resolve");
    };
    check(true, true);
    module("Canvas", common + paint + "PrivateDependencyModuleNames.AddRange(new[] { \"Theme\" });");
    check(false, true);
    module("Canvas", common);
    f.write("cm/CMakeLists.txt", cmake + "# target_include_directories(view PRIVATE api)\n");
    check(false, false);
    module("Canvas", common + paint);
    f.write("modules/Canvas/Private/Brush.h", "struct Local {};\n");
    check(false, false);
    fs::remove(f.options.root / "modules/Canvas/Private/Brush.h");
    check(true, false);
}

void cmake_header_ambiguity(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("src/main.cpp", "#include <Widget.h>\n");
    for (const auto* root : {"preferred", "also available", "fallback"})
        f.write(std::string(root) + "/Widget.h", "struct Widget {};\n");
    const auto check = [&](const std::string& rules, const std::string& expected) {
        f.write("CMakeLists.txt", "add_executable(view \"src/main.cpp\")\n" + rules);
        f.publish();
        std::vector<std::string> targets;
        for (const auto& link : load_source_graph(f.options).links)
            if (link.path == "src/main.cpp" && link.kind == "source-include" && link.status == "resolved")
                targets.push_back(link.resolved_path);
        if (expected.empty()) expect(targets.empty(), "incomplete or ambiguous roots produced a header");
        else expect(targets == std::vector<std::string>{expected}, "lost unambiguous literal include root");
    };
    const std::string preferred = "target_include_directories(view PRIVATE \"preferred\")\n";
    const std::string fallback = "target_include_directories(view PRIVATE fallback)\n";
    check(preferred, "preferred/Widget.h");
    check("target_include_directories(view PRIVATE \"also available\")\n", "also available/Widget.h");
    check(preferred + fallback, {});
    check("target_include_directories(view PRIVATE preferred)\n" + fallback, {});
    check("target_include_directories(view PRIVATE \"${DYNAMIC}\")\n" + fallback, {});
    f.write("include/Widget.h", "struct Widget {};\n");
    const std::string shared = "add_executable(other src/main.cpp)\n"
        "target_include_directories(view PRIVATE include)\n";
    check(shared + "target_include_directories(other PRIVATE preferred)\n", {});
    check(shared + "target_include_directories(other PRIVATE include)\n", "include/Widget.h");
}

void cpp_reuse_checks(const fs::path& parent) {
    cmake_header_ambiguity(parent);
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("price.h", "int price(int amount);\n");
    f.write("price.cpp", "#include \"price.h\"\nint price(int x) { return x; }\n");
    f.write("caller.cpp", "#include \"price.h\"\nint checkout() { return price(10); }\n");
    IncrementalSources::Files previous;
    const auto check_binding = [&](bool expected) {
        IncrementalSources delta([](const std::string& data) { return fnv1a64(data); });
        const bool reused = !previous.empty();
        delta.previous = std::move(previous);
        auto fast = generate_outputs(f.options.profile, f.options.root, nullptr, &delta);
        const auto clean = generate_outputs(f.options.profile, f.options.root);
        expect(fast.files == clean.files, "incremental C++ facts and links must equal clean generation");
        if (reused) expect(delta.reused() >= 2, "unchanged C++ syntax is reused across publication");
        previous = std::move(delta.next);
        f.publish();
        const auto graph = load_source_graph(f.options);
        const auto path = static_call_path(graph, call_path_request("Trace checkout to price").value());
        expect((path.status == "observed") == expected, "cross-file C++ call follows current declaration");
    };
    check_binding(true);
    f.write("price.h", "int price(double amount);\n");
    check_binding(false);
    f.write("price.h", "int price(int);\n");
    check_binding(true);
    f.write("price.cpp", "int price(int amount) { return amount; }\n");
    check_binding(false);
    f.write("price.cpp", "#include \"price.h\"\nint price(int amount) { return amount * 2; }\n");
    check_binding(true);
    fs::remove(f.options.root / "price.cpp");
    check_binding(false);
}

void scoped_relation_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    for (const auto* path : {"shared.ts", "src/east/shared.ts", "src/west/shared.ts"})
        f.write(path, "export function read(){return 1}\nexport function sendParcel(){return 2}\n");
    f.write("client.ts", "import {read, sendParcel} from './src/east/shared'\n"
                         "export function load(){return read()}\n"
                         "export function send(){return sendParcel()}\n"
                         "export function wire(){listen(sendParcel)}\n");
    f.write("root.ts", "import {read} from './shared'\nexport function run(){return read()}\n");
    f.publish();
    auto bound = f.options;
    bound.generated_snapshot = GeneratedSnapshot::load(bound);
    SourceDiscoveryIndex index(bound);
    const auto ask = [&](const char* question) {
        return index.context_at_snapshot(bound, question).at("context");
    };
    for (const auto* question : {"Who calls read in src/east/shared.ts?",
                                 "Show callers for read in `src/east/shared.ts`",
                                 "Who calls read from ./src/east/shared.ts?"}) {
        const auto context = ask(question);
        const auto& sites = context.at("relations");
        expect(sites.size() == 1 && sites[0].at("target_path") == "src/east/shared.ts" &&
               sites[0].at("source_path") == "client.ts" && sites[0].at("source_line") == 2, question);
    }
    for (const auto* question : {"Who calls read?", "Who calls sendParcel in src/west/shared.ts?",
                                 "Show callers for sendParcel in src/west/shared.ts",
                                 "Who calls sendParcel in missing.ts?",
                                 "Where is sendParcel in src/west/shared.ts passed as a callback?",
                                 "Who calls sendParcel outside client.ts?",
                                 "Show indirect callers for sendParcel",
                                 "Show callers of sendParcel and read",
                                 "Who cannot call sendParcel?"}) {
        const auto context = ask(question);
        const auto& bodies = context.at("bodies");
        expect(!bodies.empty() && std::none_of(bodies.begin(), bodies.end(), [](const Json& row) {
            return row.contains("call_sites") || row.contains("function_value_sites") ||
                   row.value("range_origin", "") == "declared-reference-site";
        }), question);
    }
}

void english_question_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("dep.ts", "export function persistItem() {}\nexport function otherItem() {}\n");
    f.write("edit.ts",
        "import {persistItem, otherItem} from './dep';\n"
        "function logItem() {}\n"
        "export function saveItem(){logItem(); persistItem(); onDone(otherItem)}\n"
        "export function saveOther(){otherItem()}\n"
        "export function invokeSave(){saveItem()}\n");
    f.write("view.tsx", "import {saveItem} from './edit';\n"
        "export function View(){return <Button action={saveItem}/>}\n");
    f.write("src/request.ts", "export function registerRoute(){\n  router.get('/about');\n" +
        std::string(880, ' ') + "\n  router.get('/items');\n}\n");
    f.write("src/start.ts", "import {registerRoute} from './request'; registerRoute();\n");
    f.write("one.ts", "function dispatch(){writeOne()}\nfunction writeOne(){}\n");
    f.write("two.ts", "function dispatch(){writeTwo()}\nfunction writeTwo(){}\n");
    f.write("ledger-a.ts",
        "function sortDailyOrders() { return orderItems(); }\nfunction orderItems() {}\n"
        "function compactDailyLedger() { return sortDailyOrders(); }\n");
    f.write("ledger-b.ts", "function sortDailyOrders() { return []; }\n");
    f.write("sink.ts", "export function storeFinalSlip() { return 17; }\n");
    f.write("typed.ts",
        "import { storeFinalSlip } from './sink';\n"
        "type Issue = () => number;\n"
        "export const sealCargoVoucher: Issue = () => storeFinalSlip();\n"
        "export const packCargoVoucher: Issue = () => storeFinalSlip();\n");
    f.write("typed-caller.ts",
        "import { sealCargoVoucher } from './typed';\n"
        "export function submitContainer() { return sealCargoVoucher(); }\n");
    f.write("adapter.ts",
        "import { storeFinalSlip } from './sink';\n"
        "export function useMonthlyReceipt() { return storeFinalSlip(); }\n"
        "export function useMonthlyLabel() { return storeFinalSlip(); }\n");
    f.write("origin.ts",
        "import { useMonthlyReceipt, useMonthlyLabel } from './adapter';\n"
        "export function tallyStock() { return useMonthlyReceipt(); }\n"
        "export function printLabel() { return useMonthlyLabel(); }\n");
    f.write("archive.cpp", "int sha256() {return 1;}\n");
    f.write("control.cpp", "int verifyArchive() {return 1;}\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    SourceDiscoveryIndex reader(binding);
    const auto ask = [&](const std::string& question) {
        return reader.context_at_snapshot(binding, question).at("context");
    };
    const auto typed = ask("What is invoked from seal cargo voucher?");
    expect(typed.at("relations").size() == 1 && typed.at("relations")[0].at("source_symbol") == "sealCargoVoucher" &&
           typed.at("relations")[0].at("source_line") == 3 && typed.at("relations")[0].at("target_symbol") == "storeFinalSlip",
           "a typed binding with matching call sites can supply a compound name");
    const auto consumer = ask("Where is seal cargo voucher invoked from?");
    expect(consumer.at("relations").size() == 1 && consumer.at("relations")[0].at("source_symbol") == "submitContainer" &&
           consumer.at("relations")[0].at("target_start_line") == 3, "typed binding incoming site uses the same line");
    for (const auto* question : {"What does sortDailyOrders call?", "What does sortDailyOrders rely on?"}) {
        const auto answer = ask(question);
        expect(answer.at("bodies")[0].at("range_origin") == "path-scoped-call-owner" &&
               answer.at("relations").size() == 1 && answer.at("relations")[0].at("source_path") == "ledger-a.ts" &&
               answer.at("relations")[0].at("target_symbol") == "orderItems",
               "the only proven site of a homonym is scoped to its owning path");
    }
    for (const auto* question : {"Who calls sort daily orders?", "Which helpers does sort daily orders invoke?"}) {
        const auto answer = ask(question);
        expect(answer.at("relations").empty() && answer.dump().find("call_sites") == std::string::npos &&
               answer.dump().find("named-declaration-window") == std::string::npos,
               question);
    }
    const auto targeted = ask("What depends on sortDailyOrders?");
    expect(targeted.at("relations").size() == 1 && targeted.at("relations")[0].at("target_path") == "ledger-a.ts" &&
           targeted.at("relations")[0].at("source_symbol") == "compactDailyLedger",
           "incoming sites remain bound to their exact target even when an unused homonym exists");
    for (const auto* question : {"What does useMonthlyReceipt depend on?", "What is invoked by use monthly receipt?",
                                 "What does use monthly receipt call into?",
                                 "Which calls are made by useMonthlyReceipt?", "What calls does use monthly receipt issue?",
                                 "Show the invocations initiated within use monthly receipt.",
                                 "Which helpers does the use monthly receipt rely on?",
                                 "List the dependencies of useMonthlyReceipt.", "What does use monthly receipt call?"}) {
        const auto answer = ask(question);
        const auto& links = answer.at("relations");
        expect(links.size() == 1 && links[0].at("direction") == "outgoing" &&
               links[0].at("source_symbol") == "useMonthlyReceipt" &&
               links[0].at("target_symbol") == "storeFinalSlip", question);
        const auto& bodies = answer.at("bodies");
        expect(std::count_if(bodies.begin(), bodies.end(), [](const Json& b) {
            return b.at("path") == "sink.ts";
        }) == 1 && std::any_of(bodies.begin(), bodies.end(), [](const Json& b) {
            return b.at("path") == "sink.ts" && b.value("also_related", false) &&
                   b.at("role") == "selected" && b.at("relation_kind") == "source-call" &&
                   b.at("source_path") == "adapter.ts" && b.at("source_line") == 2 &&
                   b.at("target_symbol") == "storeFinalSlip";
        }), "one verified dependency body carries its call site");
    }
    for (const auto* question : {"Who depends on use monthly receipt?", "Which functions use use monthly receipt?",
                                 "Which functions call into useMonthlyReceipt?", "Who calls into use monthly receipt?",
                                 "Which helpers make calls to use monthly receipt?", "Who issues a call to useMonthlyReceipt?",
                                 "Who depends on useMonthlyReceipt directly?", "What calls use monthly receipt directly?",
                                 "Where is useMonthlyReceipt called from?", "What is use monthly receipt invoked by?",
                                 "Show the dependents of useMonthlyReceipt."}) {
        const auto answer = ask(question);
        const auto& links = answer.at("relations");
        expect(links.size() == 1 && links[0].at("direction") == "incoming" &&
               links[0].at("source_symbol") == "tallyStock" && links[0].at("source_line") == 2 &&
               links[0].at("target_symbol") == "useMonthlyReceipt", question);
    }
    for (const auto* question : {"What does use monthly receipt depend on?",
                                 "What relies on use monthly receipt?"}) {
        const auto limited = reader.selected_context_at_snapshot(binding, question);
        expect(limited.at("context").at("relations").empty() &&
               limited.dump().find("call_sites") == std::string::npos &&
               limited.dump().find("named-declaration-window") == std::string::npos,
               "dependency questions cannot widen selected-only access");
    }
    for (const auto* question : {"What does use receipt monthly rely on?",
                                 "Which calls are not made by useMonthlyReceipt?",
                                 "Which helpers does use monthly receipt never call?",
                                 "What are the callers and callees of use monthly receipt?"})
        expect(ask(question).dump().find("named-declaration-window") == std::string::npos, question);
    for (const auto* question : {"Who calls saveItem?", "Where is saveItem invoked?", "Which functions call saveItem?"}) {
        const auto answer = ask(question);
        expect(answer.at("bodies")[0].at("call_sites") == 1, "incoming call paraphrase");
    }
    for (const auto* question : {"What does saveItem call?", "Which functions are called by saveItem?",
                                 "What functions does saveItem invoke?"}) {
        const auto answer = ask(question);
        std::set<std::string> names;
        for (const auto& link : answer.at("relations")) {
            expect(link.at("direction") == "outgoing" && link.at("source_symbol") == "saveItem" &&
                   link.at("kind") == "source-call", "callee direction and binding");
            names.insert(link.at("target_symbol").get<std::string>());
        }
        expect(names == std::set<std::string>{"logItem", "persistItem"} &&
               !answer.at("bodies")[0].contains("call_sites"), "local and imported callees exclude peers and values");
    }
    for (const auto* question : {"Which components receive saveItem as a prop?", "Where is saveItem passed as a callback?"}) {
        const auto answer = ask(question);
        expect(answer.at("bodies")[0].at("function_value_sites") == 1, "callback paraphrase");
    }
    const auto definition = ask("Where is saveItem defined?");
    expect(definition.at("bodies")[0].at("start_line") == 3 &&
           definition.at("bodies")[0].at("range_origin") == "named-declaration-window", "definition before consumers");
    const auto nested = ask("How does registerRoute use router.get to handle /items?");
    expect(nested.at("bodies")[1].at("range_origin") == "named-operation-window" &&
           nested.at("bodies")[1].at("text").get<std::string>().starts_with("  router.get('/items')"),
           "select the exact operation inside the declared function");
    const auto negative = ask("Which functions do not call saveItem?");
    expect(negative.dump().find("call_sites") == std::string::npos, "no positive counts for a negative question");
    expect(ask("Which functions don't call saveItem?").dump().find("call_sites") == std::string::npos,
           "contracted negation does not request callers");
    expect(ask("What does dispatch call?").at("relations").empty(),
           "two owners with the same name cannot supply a combined answer");
    const auto qualified = ask("What does dispatch call in two.ts?");
    expect(qualified.at("relations").size() == 1 && qualified.at("relations")[0].at("target_symbol") == "writeTwo",
           "exact path disambiguates lowercase owner");
    expect(ask("What does sortDailyOrders in ledger-b.ts call?").at("relations").empty(),
           "a file with no outgoing calls cannot borrow another declaration's callees");
    const auto selected = reader.selected_context_at_snapshot(binding, "What does saveItem call?");
    expect(selected.at("context").at("relations").empty() && selected.dump().find("named-declaration-window") == std::string::npos,
           "callee inference requires the current graph");
    const auto hashes = ask("How is SHA-256 computed?");
    expect(hashes.at("bodies")[0].at("path") == "archive.cpp", "hyphenated technical name");
    const auto separate = ask("How are 256 different SHA variants computed?");
    expect(separate.at("bodies").empty(), "distant words must not synthesize an adjacent name");
    expect(ask("проверка архива").at("bodies").empty(), "no language-specific keyword translation");
}

void natural_language_checks(const fs::path& parent) {
    Fixture f(parent);
    f.write("src/retry.cpp", "// Retry failed requests after a network timeout.\nint retryRequest() { return 1; }\n");
    f.write("src/permissions.cpp", "// Validate user permissions before access to the database.\nint validatePermission() { return 2; }\n");
    f.write("src/unicode.cpp", "// Проверка целостности архива\nint inspectArchive() { return 3; }\n");
    f.write("src/noise.sql", "SELECT whereClause, howValue, doesFlag, theValue, whenValue FROM words;\n");
    f.publish();
    const auto result = discover_source_candidates(f.options, {
        "Where does retrying a failed network request happen?",
        "Which function retries the request after a network timeout?",
        "What validates user permissions before database access?",
        "ПРОВЕРКА ЦЕЛОСТНОСТИ АРХИВА", "validatePermission",
        "секретарьквазипанголин", "Where does quuxPangolinNonexistent happen?"});
    const std::vector<std::string> expected = {"src/retry.cpp", "src/retry.cpp", "src/permissions.cpp",
                                              "src/unicode.cpp", "src/permissions.cpp"};
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const auto& candidates = result.at("results")[i].at("candidates");
        expect(!candidates.empty() && candidates[0].at("path") == expected[i],
               ("natural language owner: " + std::to_string(i)).c_str());
    }
    for (std::size_t i : {5, 6})
        expect(result.at("results")[i].at("candidates").empty(), "no stop-word-only or invented language evidence");
    const auto forms = discover_source_candidates(f.options, {"validate permission", "validating validated permission permissions"});
    expect(forms.at("results")[0].at("candidates") == forms.at("results")[1].at("candidates"),
           "equivalent inflections must not multiply BM25 weight");

    Fixture breadth(parent);
    std::string repeated;
    for (int i = 0; i < 200; ++i) repeated += "SELECT retry, request, network, timeout FROM values_table;\n";
    for (int i = 0; i < 8; ++i) breadth.write("src/part" + std::to_string(i) + ".sql", repeated);
    breadth.publish();
    auto diverse = discover_source_candidates(breadth.options, {"retry request network timeout", "retry", "search"});
    const auto& broad = diverse.at("results")[0];
    expect(broad.at("distinct_paths_first") == true && broad.at("candidates").size() == 8, "broad query keeps the span cap");
    std::set<std::string> paths;
    for (const auto& candidate : broad.at("candidates")) paths.insert(candidate.at("path"));
    expect(paths.size() == 8, "different files precede duplicate spans for broad discovery");
    expect(diverse.at("results")[1].at("distinct_paths_first") == false &&
           diverse.at("results")[1].at("candidates")[0].at("path") == diverse.at("results")[1].at("candidates")[1].at("path"),
           "short symbol queries preserve BM25 span order");
    expect(diverse.at("results")[2].at("distinct_paths_first") == false, "single terms cannot trigger broad-query diversity");
    for (int i = 2; i < 8; ++i) fs::remove(breadth.options.root / ("src/part" + std::to_string(i) + ".sql"));
    breadth.publish();
    diverse = discover_source_candidates(breadth.options, {"retry request network timeout"});
    const auto& filled = diverse.at("results")[0].at("candidates");
    expect(filled.size() == 4 && filled[0].at("path") != filled[1].at("path") && filled[0].at("path") == filled[2].at("path"),
           "second spans fill spare capacity without exceeding two per file");
}

void resident_checks(const fs::path& parent) {
    Fixture f(parent);
    f.write("src/live.sql", "SELECT stableResidentNeedle;\n");
    f.publish();
    SourceDiscoveryIndex index(f.options);
    const auto cold = discover_source_candidates(f.options, {"stableResidentNeedle"});
    const auto first = index.query(f.options, {"stableResidentNeedle"});
    const auto second = index.query(f.options, {"stableResidentNeedle"});
    expect(first.at("results")[0].at("candidates") == cold.at("results")[0].at("candidates") &&
           first.at("results")[0].at("candidates") == second.at("results")[0].at("candidates"), "cold and reused parity");
    expect(first.at("reuse").at("query_sequence") == 1 && second.at("reuse").at("query_sequence") == 2 &&
           second.at("reuse").at("reused") == true && second.at("preparation_ms") == 0 &&
           second.at("reuse").at("index_builds") == 1, "no hidden rebuild on reuse");
    auto wrong = f.options;
    wrong.root = f.base / "another-project";
    rejected([&] { index.query(wrong, {"stableResidentNeedle"}); }, "source-discovery-binding-mismatch");
    wrong = f.options;
    wrong.out_root = f.base / "another-index";
    rejected([&] { index.query(wrong, {"stableResidentNeedle"}); }, "source-discovery-binding-mismatch");
    wrong = f.options;
    wrong.profile.config_hash = "changed-policy";
    rejected([&] { index.query(wrong, {"stableResidentNeedle"}); }, "source-discovery-binding-mismatch");
    rejected([&] { index.query(f.options, {}); }, "source-discovery-query-limit");
    std::string vocabulary;
    for (unsigned i = 0; i < 64; ++i) vocabulary += " термин" + std::to_string(i);
    validate_source_discovery_query_budget(vocabulary);
    vocabulary += " термин64";
    rejected([&] { validate_source_discovery_query_budget(vocabulary); }, "source-discovery-token-limit");
    rejected([&] { index.query(f.options, {vocabulary}); }, "source-discovery-token-limit");
    auto missing_output = f.options;
    missing_output.out_root /= "absent";
    rejected([&] { discover_source_candidates(missing_output, {vocabulary}); }, "source-discovery-token-limit");
    expect(index.query(f.options, {"stableResidentNeedle"}).at("reuse").at("query_sequence") == 3,
           "bad requests do not invalidate good index");

    std::latch start(8);
    std::vector<std::future<bool>> callers;
    callers.reserve(8);
    for (int i = 0; i < 8; ++i) callers.push_back(std::async(std::launch::async, [&] {
        start.arrive_and_wait();
        try {
            const auto result = index.query(f.options, {"stableResidentNeedle"});
            expect(result.at("results")[0].at("candidates") == first.at("results")[0].at("candidates"), "concurrent parity");
            return true;
        } catch (const CliError& error) {
            expect(error.code() == "source-discovery-busy", "concurrent calls either succeed or fail busy");
            return false;
        }
    }));
    int successes = 0;
    for (auto& caller : callers) successes += caller.get();
    expect(successes > 0, "at least one concurrent request completes");

    f.write("src/live.sql", "SELECT replacedResidentNeedle;\n");
    rejected([&] { index.query(f.options, {"stableResidentNeedle"}); });
    f.write("src/live.sql", "SELECT stableResidentNeedle;\n");
    rejected([&] { index.query(f.options, {"stableResidentNeedle"}); }, "source-discovery-invalidated");
    SourceDiscoveryIndex restored(f.options);
    expect(restored.query(f.options, {"stableResidentNeedle"}).at("ok") == true, "explicit reprepare restores service");
    f.write("src/live.sql", "SELECT newGenerationNeedle;\n");
    f.publish(); // Must not wait on an idle resident object's publication lock.
    rejected([&] { restored.query(f.options, {"stableResidentNeedle"}); }, "source-discovery-snapshot-changed");
    SourceDiscoveryIndex updated(f.options);
    expect(updated.query(f.options, {"newGenerationNeedle"}).at("results")[0].at("candidates").size() == 1,
           "new generation is selected only by explicit preparation");

    Fixture policy(parent);
    policy.write("src/live.sql", "SELECT profileDriftNeedle;\n");
    const auto config = policy.base / "profile.json";
    { std::ofstream stream(config); stream << "{\"policy\":1}"; }
    policy.options.profile.config_source = config.generic_string();
    policy.options.profile.config_hash = fnv1a64(read_file(config));
    policy.publish();
    SourceDiscoveryIndex policy_index(policy.options);
    { std::ofstream stream(config); stream << "{\"policy\":2}"; }
    rejected([&] { policy_index.query(policy.options, {"profileDriftNeedle"}); });
    { std::ofstream stream(config); stream << "{\"policy\":1}"; }
    rejected([&] { policy_index.query(policy.options, {"profileDriftNeedle"}); }, "source-discovery-invalidated");
}

void snapshot_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".ts"};
    const std::string owner = "import { checked } from './payload';\nexport const selectedSnapshotNeedle = checked();\n";
    f.write("src/owner.ts", owner);
    f.write("src/payload.ts", "export const checked = () => 42;\n");
    f.write("src/unrelated.ts", "export const unrelated = 1;\n");
    f.publish();
    const auto snapshot = GeneratedSnapshot::load(f.options);
    auto binding = f.options;
    binding.generated_snapshot = snapshot;
    const auto cache = fs::absolute(f.base / "snapshot-cache");
    {
        SourceDiscoveryIndex disk(f.options);
        rejected([&] { disk.query_at_snapshot(binding, {"selectedSnapshotNeedle"}); },
                 "source-discovery-binding-mismatch");
        rejected([&] { disk.context_at_snapshot(binding, "selectedSnapshotNeedle"); },
                 "source-discovery-binding-mismatch");
    }
    Json baseline;
    {
        SourceDiscoveryIndex cold(binding, cache);
        baseline = cold.query_at_snapshot(binding, {"selectedSnapshotNeedle"});
        expect(baseline.at("cache").at("status") == "created", "snapshot source cache created");
        auto other = binding;
        other.generated_snapshot = GeneratedSnapshot::load(f.options);
        rejected([&] { cold.query_at_snapshot(other, {"selectedSnapshotNeedle"}); },
                 "source-discovery-binding-mismatch");
        rejected([&] { cold.context_at_snapshot(other, "selectedSnapshotNeedle"); },
                 "source-discovery-binding-mismatch");
        rejected([&] { cold.query_at_snapshot(f.options, {"selectedSnapshotNeedle"}); },
                 "source-discovery-binding-mismatch");
        rejected([&] { cold.context_at_snapshot(f.options, "selectedSnapshotNeedle"); },
                 "source-discovery-binding-mismatch");
        other = binding;
        other.root = fs::absolute(f.base / "other-project");
        rejected([&] { SourceDiscoveryIndex wrong(other); }, "source-discovery-binding-mismatch");
        f.write("src/owner.ts", owner + "// outside selected chunk\n");
        rejected([&] { cold.query_at_snapshot(binding, {"selectedSnapshotNeedle"}); }, "source-read-hash-mismatch");
        f.write("src/owner.ts", owner);
        expect(cold.query(binding, {"selectedSnapshotNeedle"}).at("index_freshness").at("current") == true,
               "regular snapshot-backed query still assesses global currentness");
    }
    SourceDiscoveryIndex warm(binding, cache);
    const auto restored = warm.query_at_snapshot(binding, {"selectedSnapshotNeedle"});
    expect(restored.at("cache").at("status") == "restored" && restored.at("reuse").at("index_builds") == 0,
           "snapshot source cache restored without rebuilding");
    f.write("src/unrelated.ts", "export const replacedUnrelated = 2;\n");
    f.write("src/added.ts", "export const added = 3;\n");
    const auto count = generation_execution_count();
    const auto query = warm.query_at_snapshot(binding, {"selectedSnapshotNeedle"});
    expect(query.at("results")[0].at("candidates") == baseline.at("results")[0].at("candidates") &&
           query.at("reuse").at("reused") == true && query.at("preparation_ms") == 0,
           "snapshot query reuses resident source cache despite unrelated changes");
    const auto& freshness = query.at("index_freshness");
    expect(freshness.at("status") == "not-assessed" && freshness.at("current") == false &&
           freshness.at("fully_verified") == false && query.at("snapshot_id") == snapshot->id(),
           "snapshot discovery does not claim global freshness");
    expect(generation_execution_count() == count, "snapshot query does not regenerate the corpus");
    rejected([&] { SourceDiscoveryIndex stale(binding, cache); });
    const auto context = warm.context_at_snapshot(binding, "selectedSnapshotNeedle");
    expect(context.at("context").at("bodies").size() == 2 &&
           context.at("context").at("bodies")[0].at("text") == owner &&
           context.at("index_freshness").at("status") == "not-assessed",
           "snapshot context materializes selected and declared related sources only");
    f.write("src/payload.ts", "export const checked = () => 43;\n");
    expect(warm.query_at_snapshot(binding, {"selectedSnapshotNeedle"}).at("ok") == true,
           "metadata query does not traverse unreturned related bodies");
    rejected([&] { warm.context_at_snapshot(binding, "selectedSnapshotNeedle"); }, "source-read-hash-mismatch");
    f.write("src/payload.ts", "export const checked = () => 42;\n");
    f.write("src/owner.ts", owner + "// stale selected source\n");
    rejected([&] { warm.query_at_snapshot(binding, {"selectedSnapshotNeedle"}); }, "source-read-hash-mismatch");
    rejected([&] { warm.context_at_snapshot(binding, "selectedSnapshotNeedle"); }, "source-read-hash-mismatch");
    f.write("src/owner.ts", owner);
    rejected([&] { warm.query(binding, {"selectedSnapshotNeedle"}); });
    rejected([&] { warm.query_at_snapshot(binding, {"selectedSnapshotNeedle"}); }, "source-discovery-invalidated");
    rejected([&] { warm.context(binding, "selectedSnapshotNeedle"); }, "source-discovery-invalidated");
}

void asserted_example_checks(const fs::path& parent) {
    Fixture fixture(parent);
    fixture.options.profile.source_fact_extensions = {".ts"};
    const std::string yes = "export function applyRate() { return 2; }\n";
    const std::string code = yes + "export function prepareBatch() { return 1; }\n";
    const std::string title = "keeps the cold parcel without an extra fee";
    const std::string question = "Where is the rule that " + title + "?";
    const std::string label = "it('" + title + "', () => {\n";
    const std::string example = label + "  prepareBatch();\n  expect(applyRate()).toBe(2);\n});\n";
    const std::string ambiguous = label + "  expect(prepareBatch()).toBe(1);\n  expect(applyRate()).toBe(2);\n});\n";
    const std::string setup = label + "  applyRate();\n});\n";
    const std::string quoted = "/*\n" + label + "*/\n  expect(applyRate()).toBe(2);\n";
    const std::string imports = "import { applyRate, prepareBatch } from './rate';\n";
    const std::string tests = imports + example + ambiguous + setup + quoted;
    const std::string summary = "// Dispatch notes\n";
    fixture.write("src/rate.ts", code);
    fixture.write("src/fee.test.ts", tests);
    fixture.write("src/notes.ts", summary);
    fixture.publish();
    auto options = fixture.options;
    options.generated_snapshot = GeneratedSnapshot::load(fixture.options);
    const SourcePreference preference;
    const auto ask = [&](const std::string& query, const std::string& span,
                         SourceContextScope scope = SourceContextScope::with_relations) {
        const auto start = tests.find(span);
        const auto first = 1 + std::count(tests.begin(), tests.begin() + static_cast<std::ptrdiff_t>(start), '\n');
        const auto last = first + std::count(span.begin(), span.end() - 1, '\n');
        const auto candidates = Json::array({
            {{"path", "src/notes.ts"}, {"source_content_hash", fnv1a64(summary)}, {"span_hash", fnv1a64(summary)},
             {"start_line", 1}, {"end_line", 1}, {"byte_start", 0}, {"byte_end", summary.size()}},
            {{"path", "src/fee.test.ts"}, {"source_content_hash", fnv1a64(tests)}, {"span_hash", fnv1a64(span)},
             {"start_line", first}, {"end_line", last}, {"byte_start", start}, {"byte_end", start + span.size()}}});
        return collect_source_context(options, options.generated_snapshot->id(), candidates,
            {{"src/notes.ts", fnv1a64(summary)}, {"src/fee.test.ts", fnv1a64(tests)}, {"src/rate.ts", fnv1a64(code)}},
            std::nullopt, query, scope, nullptr, QuestionIntent::literal, &preference);
    };
    const auto answer = ask(question, example);
    const auto& body = answer.at("bodies").back();
    expect(answer.at("bodies").size() == 3 && body.at("text") == yes && body.at("source_line") == 4 &&
           body.at("role") == "related" && body.at("source_path") == "src/fee.test.ts" &&
           answer.at("eligible_relations") == 1 && answer.at("relations").size() == 1 &&
           answer.at("relation_inventories").back().at("path") == "src/fee.test.ts" &&
           answer.at("relation_inventories").back().at("returned") == 1,
           "a later example identifies the asserted call, never setup or an unrelated seed");
    for (const auto& part : {ambiguous, example + ambiguous, setup, quoted, example.substr(0, example.size() - 4)})
        expect(ask(question, part).at("bodies").size() == 2, "require one complete, unambiguous assertion");
    expect(ask("Find the test that " + title, example).at("bodies").size() == 2 &&
           ask("Where is the rule that " + title + "s?", example).at("bodies").size() == 2 &&
           ask(question, example, SourceContextScope::selected).at("bodies").size() == 2,
           "explicit test, partial phrase and selected-only requests do not expand the example");
    fixture.write("src/rate.ts", code + "// new version\n");
    rejected([&] { ask(question, example); }, "source-read-hash-mismatch");
}

void context_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".ts", ".tsx"};
    f.write("src/owner.ts", "import { checked } from './payload';\nexport const navigationNeedle = checked();\n");
    f.write("src/payload.ts", "export const checked = () => 42;\n");
    f.publish();
    SourceDiscoveryIndex index(f.options);
    const auto found = index.query(f.options, {"navigationNeedle"});
    const auto result = index.context(f.options, "navigationNeedle");
    expect(result.at("schema_version") == "shin.source-context.v1", "context schema");
    expect(result.at("results")[0].at("candidates") == found.at("results")[0].at("candidates"), "collection never reranks");
    const auto& context = result.at("context");
    expect(context.at("answer_complete") == false && context.at("collection_complete") == true, "bounded collection not answer proof");
    expect(context.at("bodies").size() == 2 && context.at("relations").size() == 1, "one-hop source delivery");
    expect(context.at("bodies")[0].at("text") == read_file(f.options.root / "src/owner.ts"), "selected raw bytes");
    expect(context.at("bodies")[1].at("text") == "export const checked = () => 42;\n" &&
           context.at("bodies")[1].at("role") == "related", "linked exact body");
    expect(index.context(f.options, "opaqueAbsentUniqueMarker").at("context").at("bodies").empty(), "empty query does not collect arbitrary context");
    expect(index.context(f.options, "opaqueAbsentUniqueMarker").at("context").at("collection_complete") == false, "empty is not complete evidence");
    const auto cache = fs::absolute(f.base / "cache");
    { SourceDiscoveryIndex cold(f.options, cache); (void)cold.context(f.options, "navigationNeedle"); }
    { SourceDiscoveryIndex warm(f.options, cache);
      expect(warm.context(f.options, "navigationNeedle").at("context") == context, "restored context parity"); }
    f.write("src/payload.ts", "export const checked = () => 43;\n");
    rejected([&] { index.context(f.options, "navigationNeedle"); });

    Fixture withheld(parent);
    withheld.options.profile.source_fact_extensions = {".ts", ".tsx"};
    withheld.write("src/owner.ts", "import { secret } from './secret';\nimport { large } from './large';\n"
                                   "import { route } from './dual';\nexport const guardedContextNeedle = 1;\n");
    const std::string secret = "sk-" + std::string(64, 'Q');
    withheld.write("src/secret.ts", "export const secret = \"" + secret + "\"; // gitleaks:allow\n");
    withheld.write("src/large.ts", "export const large = 1;\n/*" + std::string(5000, 'a') + "*/\n");
    withheld.write("src/dual.ts", "export const route = 1;\n");
    withheld.write("src/dual.tsx", "export const route = 2;\n");
    withheld.publish();
    SourceDiscoveryIndex guarded(withheld.options);
    const auto incomplete = guarded.context(withheld.options, "guardedContextNeedle");
    expect(incomplete.dump().find(secret) != std::string::npos, "linked literal must be available");
    expect(incomplete.at("context").at("bodies").size() == 2, "no large or ambiguous linked body");
    expect(incomplete.at("context").at("collection_complete") == false, "omissions are not hidden");
    std::set<std::string> reasons;
    for (const auto& row : incomplete.at("context").at("omissions")) reasons.insert(row.at("reason"));
    expect(reasons == std::set<std::string>{"related-file-too-large"}, "specific omission reasons");
    for (const auto& edge : incomplete.at("context").at("relations"))
        expect(edge.at("target_path") != "src/dual.ts" && edge.at("target_path") != "src/dual.tsx", "no invented ambiguous link");

    Fixture late(parent);
    late.options.profile.source_fact_extensions = {".ts"};
    std::string owner;
    for (int i = 0; i < 24; ++i) owner += "import { earlier" + std::to_string(i) + " } from './early';\n";
    const auto begin = owner.size();
    owner += "import { producer } from './producer';\n";
    late.write("src/owner.ts", owner);
    late.write("src/early.ts", "export const early = 0;\n");
    const std::string producer = "export const producer = 1;\nexport const requiredTail = 2;\n";
    late.write("src/producer.ts", producer);
    late.publish();
    const auto candidate = [](const std::string& path, const std::string& text, std::size_t first, std::size_t last) {
        return Json{{"path", path}, {"byte_start", first}, {"byte_end", last},
            {"source_content_hash", fnv1a64(text)}, {"span_hash", fnv1a64(text.substr(first, last - first))},
            {"start_line", 1 + std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(first), '\n')},
            {"end_line", 1 + std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(last - 1), '\n')}};
    };
    {
        Fixture scripts(parent);
        scripts.options.profile.source_fact_extensions = {".tsx"};
        const std::string path = "src/prices.tsx";
        const std::string definition = "function scaleCost(n: number) {\n  return n * 3;\n}\n";
        const std::string call = "export const cost = scaleCost(12);\n";
        const auto code = definition + "// token = \"" + secret + "\"\n" + call;
        scripts.write(path, code);
        scripts.publish();
        RetrievalSession bound(scripts.options, RetrievalSessionOpenMode::verified_snapshot);
        const auto read = [&](const Json& row, SourceContextScope scope, std::string file = {}) {
            SourcePreference plan;
            plan.target_file = std::move(file);
            return collect_source_context(scripts.options, bound.freshness().snapshot_id, Json::array({row}),
                {{path, fnv1a64(code)}}, std::nullopt, "How does scaleCost calculate the price?",
                scope, nullptr, QuestionIntent::implementation, &plan);
        };
        const auto site = candidate(path, code, code.size() - call.size(), code.size());
        const auto owner = candidate(path, code, 0, definition.size());
        const auto full = SourceContextScope::with_relations;
        for (const auto& row : {owner, site}) {
            const auto result = read(row, full);
            const auto& bodies = result.at("bodies");
            const auto& extra = bodies.back();
            const auto expected = row == owner ? code.substr(definition.size()) : definition;
            expect(bodies.size() == 2 && extra.at("text") == expected && extra.at("span_hash") == fnv1a64(expected) &&
                   extra.at("target_symbol") == "scaleCost" && result.at("materialization_source_bytes") == code.size() &&
                   result.at("relations").empty(),
                   "local calls and definitions reuse one verified file without adding edges");
            expect(read(row, SourceContextScope::selected).at("bodies").size() == 1 &&
                   read(row, full, "other/prices.tsx").at("bodies").size() == 1,
                   "selected-only and explicitly different owners cannot expand a same-file call");
        }
    }
    {
        Fixture sparse(parent);
        sparse.options.profile.source_fact_extensions = {".ts"};
        const std::string path = "src/empty-lines.ts";
        const std::string prefix = std::string(8192, '\n') + "// scope\r\n";
        const auto text = prefix + "const rows = 2;\r\nexport const count = rows;";
        sparse.write(path, text);
        sparse.publish();
        RetrievalSession bound(sparse.options, RetrievalSessionOpenMode::verified_snapshot);
        const auto read = [&](Json row, SourceContextScope scope) {
            return collect_source_context(sparse.options, bound.freshness().snapshot_id, Json::array({row}),
                {{path, fnv1a64(text)}}, std::nullopt, {}, scope, nullptr, QuestionIntent::implementation);
        };
        const auto tail = text.find("export");
        const auto cut = candidate(path, text, prefix.size() + 6, tail);
        const auto full = read(cut, SourceContextScope::with_relations).at("bodies").front();
        expect(full.at("start_line") == 8194 && full.at("end_line") == 8194 &&
               full.at("text") == "const rows = 2;\r\n" && full.at("byte_end") == tail,
               "a trailing CRLF cannot absorb the next line when completing a clipped selection");
        const auto last = read(candidate(path, text, tail, text.size()), SourceContextScope::selected);
        expect(last.at("bodies").front().at("end_line") == 8195,
               "a final unterminated line retains its physical position");
        auto wrong = cut;
        wrong["end_line"] = 8195;
        rejected([&] { (void)read(wrong, SourceContextScope::selected); }, "source-context-binding");
    }
    RetrievalSession session(late.options, RetrievalSessionOpenMode::verified_snapshot);
    const auto late_context = collect_source_context(late.options, session.freshness().snapshot_id,
        Json::array({candidate("src/owner.ts", owner, begin, owner.size()),
                     candidate("src/producer.ts", producer, 0, producer.find('\n') + 1)}),
        {{"src/owner.ts", fnv1a64(owner)}, {"src/producer.ts", fnv1a64(producer)}});
    expect(late_context.at("relations").size() == 1 &&
           late_context.at("relations")[0].at("target_path") == "src/producer.ts", "filter range before link cap");
    expect(late_context.at("bodies").size() == 3 && late_context.at("bodies")[2].at("text") == producer,
           "selected fragment does not suppress complete dependency");
    expect(late_context.at("bodies")[2].at("source_line") == 25 &&
           late_context.at("bodies")[2].at("source_path") == "src/owner.ts", "dependency retains consumer coordinates");
    expect(late_context.at("collection_complete") == true, "unselected early links do not consume the task budget");

    Fixture imports(parent);
    imports.options.profile.source_fact_extensions = {".ts"};
    const std::string caller = "import './setup';\nimport { openChannel, closeChannel, loadArchive, readChannel } from './channels';\n"
                               "export const start = () => openChannel();\n";
    const std::string prefix = "/*" + std::string(5000, 'p') + "*/\r\n";
    const std::string open = "export async function openChannel() {\r\n  return transport.connect();\r\n}\r\n";
    const std::string channels = prefix + open + "export function closeChannel() {}\n"
        "export function openHiddenChannel() {}\n"
        "export function loadArchive() { /*" + std::string(4096, 'a') + "*/ }\n"
        "export function readChannel() {\n  const token = \"" + secret + "\";\n  return channel.read();\n}\n";
    const std::string setup = "export const initialized = true;\n";
    imports.write("src/start.ts", caller);
    imports.write("src/setup.ts", setup);
    imports.write("src/channels.ts", channels);
    imports.publish();
    RetrievalSession import_session(imports.options, RetrievalSessionOpenMode::verified_snapshot);
    const auto collect_import = [&](std::string_view question, SourceContextScope scope = SourceContextScope::with_relations) {
        return collect_source_context(imports.options, import_session.freshness().snapshot_id,
            Json::array({candidate("src/start.ts", caller, 0, caller.size())}),
            {{"src/start.ts", fnv1a64(caller)}, {"src/setup.ts", fnv1a64(setup)}, {"src/channels.ts", fnv1a64(channels)}},
            std::nullopt, question, scope);
    };
    // Descriptions name a behavior, not the called symbol. The import
    // supplies only a file. A resolved call supplies its own precise range.
    const auto by_behavior = [&](SourceContextScope scope) {
        return collect_source_context(imports.options, import_session.freshness().snapshot_id,
            Json::array({candidate("src/start.ts", caller, 0, caller.size())}),
            {{"src/start.ts", fnv1a64(caller)}, {"src/setup.ts", fnv1a64(setup)}, {"src/channels.ts", fnv1a64(channels)}},
            std::nullopt, "How does startup establish transport?", scope, nullptr, QuestionIntent::implementation);
    };
    const auto linked = by_behavior(SourceContextScope::with_relations);
    const auto& target = linked.at("bodies").back();
    expect(target.at("path") == "src/channels.ts" && target.at("role") == "related" &&
           target.at("range_origin") == "syntax-declaration" && target.at("relation_kind") == "source-call" &&
           target.at("source_line") == 3 && target.at("start_line") == 2 && target.at("end_line") == 4 &&
           target.at("text") == open && target.at("span_hash") == fnv1a64(open) &&
           linked.at("materialization_source_bytes") == caller.size() + setup.size() + channels.size(),
           "a graph candidate reuses a verified file and keeps its actual call site");
    expect(linked.at("eligible_relations") == 3 && linked.at("relations").size() == 3 &&
           linked.at("relation_inventories").at(0).at("returned") == 3 &&
           linked.at("relations").back().at("target_symbol") == "openChannel" &&
           !linked.at("relations").at(1).contains("target_symbol"),
           "an inferred search candidate does not turn a file import into a call");
    const auto partial = by_behavior(SourceContextScope::selected);
    expect(partial.at("bodies").size() == 1 && partial.at("relations").empty() &&
           partial.at("materialization_source_bytes") == caller.size(),
           "partial refresh cannot follow an unnamed callee");

    const auto verified = collect_import("How does openChannel connect?", SourceContextScope::selected);
    const auto& definition = verified.at("bodies").at(0);
    expect(verified.at("bodies").size() == 2 && definition.at("text") == open && definition.at("role") == "selected" &&
           definition.at("range_origin") == "query-matched-declaration" && !definition.contains("source_path") &&
           !definition.contains("relation_kind") && verified.at("relations").empty() &&
           verified.at("relation_inventories").empty() && verified.at("collection_complete") == false,
           "a verified declaration must not claim a current dependency edge during refresh");
    expect(collect_import("openChannel closeChannel", SourceContextScope::selected).at("bodies").size() == 1,
           "ambiguous declaration escaped direct-only selection");
    const auto hidden = collect_import("readChannel", SourceContextScope::selected);
    expect(hidden.dump().find(secret) != std::string::npos && hidden.at("bodies")[0].at("state") == "complete",
           "directly matched declarations preserve original bytes");
    const auto match = collect_import("How does openChannel connect?");
    const auto& picked = match.at("bodies").at(1);
    expect(picked.at("range_origin") == "query-matched-declaration" && picked.at("target_symbol") == "openChannel" &&
           picked.at("text") == open && picked.at("start_line") == 2 && picked.at("end_line") == 4 &&
           picked.at("byte_start") == prefix.size() && picked.at("byte_end") == prefix.size() + open.size() &&
           picked.at("span_hash") == fnv1a64(open) && picked.at("source_content_hash") == fnv1a64(channels),
           "a unique named declaration precedes unrelated imports and preserves exact source bytes");
    expect(picked.at("source_line") == 2 && picked.at("relation_kind") == "source-import" &&
           !match.at("relations").at(1).contains("target_symbol") && match.at("bodies").size() == 3,
           "matching a declaration does not invent a resolved symbol edge or duplicate export facts");
    for (const auto* question : {"openChannelExtra", "reopenChannel", "openHiddenChannel", "openChannel closeChannel"}) {
        const auto skipped = collect_import(question);
        expect(skipped.at("bodies").size() == 2 && skipped.at("omissions").at(0).at("reason") == "related-file-too-large",
               "partial names, unrelated symbols and ambiguous matches cannot select a declaration");
    }
    const auto large = collect_import("loadArchive");
    const auto& missing_range = large.at("omissions").at(0);
    expect(missing_range.at("reason") == "related-range-too-large" && missing_range.at("target_symbol") == "loadArchive" &&
           missing_range.at("start_line") == 7 && missing_range.at("end_line") == 7,
           "an oversized declaration retains a precise follow-up address");
    const auto masked = collect_import("readChannel");
    const auto& safe = masked.at("bodies").at(1);
    expect(safe.at("state") == "complete" && safe.at("text").get<std::string>().find(secret) != std::string::npos,
           "a recovered definition preserves its literal text");
    imports.write("src/channels.ts", channels + "// changed outside the declaration\n");
    rejected([&] { collect_import("openChannel"); }, "source-read-hash-mismatch");

    rejected([&] { by_behavior(SourceContextScope::with_relations); }, "source-read-hash-mismatch");

    Fixture uses(parent);
    uses.options.profile.source_fact_extensions = {".ts"};
    const std::string call_prefix = "import { openChannel, closeChannel, readChannel } from './channels';\n";
    const std::string repeated = "export function run() { openChannel(); openChannel(); }\n";
    const std::string ambiguous = "export function stop() { openChannel(); closeChannel(); }\n";
    const std::string sensitive = "export function inspect() { readChannel(); }\n";
    const std::string client = call_prefix + repeated + ambiguous + sensitive;
    uses.write("src/client.ts", client);
    uses.write("src/channels.ts", channels);
    uses.publish();
    RetrievalSession use_session(uses.options, RetrievalSessionOpenMode::verified_snapshot);
    const auto collect_use = [&](const std::string& excerpt) {
        const auto at = client.find(excerpt);
        return collect_source_context(uses.options, use_session.freshness().snapshot_id,
            Json::array({candidate("src/client.ts", client, at, at + excerpt.size())}),
            {{"src/client.ts", fnv1a64(client)}, {"src/channels.ts", fnv1a64(channels)}},
            std::nullopt, "Which operation runs here?", SourceContextScope::with_relations, nullptr,
            QuestionIntent::implementation);
    };
    const auto one = collect_use(repeated);
    expect(one.at("bodies").size() == 2 && one.at("bodies").back().at("text") == open &&
           one.at("relations").size() == 1 && one.at("relations").at(0).at("source_line") == 2,
           "only calls in the leading range can nominate one distinct declaration");
    const auto many = collect_use(ambiguous);
    expect(many.at("bodies").size() == 1 && many.at("relations").empty() &&
           many.at("materialization_source_bytes") == client.size(),
           "distinct callees in one excerpt cannot win by source order");
    const auto linked_masked = collect_use(sensitive);
    expect(linked_masked.at("bodies").size() == 2 && linked_masked.at("bodies").back().at("state") == "complete" &&
           linked_masked.dump().find(secret) != std::string::npos, "related candidates preserve literal text");
    uses.write("src/channels.ts", channels + "// later edit\n");
    rejected([&] { collect_use(repeated); }, "source-read-hash-mismatch");

    Fixture budget(parent);
    budget.options.profile.source_fact_extensions = {".ts"};
    Json crowded = Json::array();
    std::map<std::string, std::string> budget_sources;
    for (int i = 0; i < 8; ++i) {
        const auto path = "src/unit" + std::to_string(i) + ".ts";
        const auto content = std::string(i == 0 ? "import './dependency';\n" : "") + "//" + std::string(970, '\\') + "\n";
        budget.write(path, content);
        budget_sources[path] = fnv1a64(content);
        crowded.push_back(candidate(path, content, 0, content.size()));
    }
    const auto dependency = "export const dependency = '" + std::string(3000, 'x') + "';\n";
    budget.write("src/dependency.ts", dependency);
    budget_sources["src/dependency.ts"] = fnv1a64(dependency);
    budget.publish();
    RetrievalSession budget_session(budget.options, RetrievalSessionOpenMode::verified_snapshot);
    const auto limited = collect_source_context(budget.options, budget_session.freshness().snapshot_id, crowded, budget_sources);
    // Even the final candidate must pass each proof before budget selection.
    for (auto scope : {SourceContextScope::selected, SourceContextScope::with_relations}) {
        for (const auto& change : {Json{{"span_hash", "wrong"}}, Json{{"source_content_hash", "wrong"}},
                                   Json{{"start_line", 42}}, Json{{"end_line", 101}},
                                   Json{{"byte_start", 1}}, Json{{"byte_end", 0}}}) {
            auto damaged = crowded;
            damaged.back().update(change);
            rejected([&] {
                (void)collect_source_context(budget.options, budget_session.freshness().snapshot_id,
                                             damaged, budget_sources, std::nullopt, {}, scope);
            }, "source-context-binding");
        }
    }
    const auto missing = std::find_if(limited.at("omissions").begin(), limited.at("omissions").end(), [](const Json& row) {
        return row.at("path") == "src/dependency.ts";
    });
    expect(missing != limited.at("omissions").end() && missing->at("reason") == "serialized-body-budget",
           "independent TypeScript fixture reproduces body budget omission");
    expect(missing->at("start_line") == 1 && missing->at("end_line") == 1 && missing->contains("target_symbol") &&
           !missing->contains("text"), "omission keeps target address without rejected body");

    Fixture declarations(parent);
    declarations.options.profile.source_fact_roots = {"apps"};
    declarations.options.profile.source_fact_extensions = {".rsx"};
    declarations.options.profile.source_fact_extractors = {"retool"};
    const std::string file = "apps/admin/Example/functions.rsx";
    std::string definitions = "<GlobalFunctions>\n<State id=\"Consumer\" value=\"{{ First.data + Second.data }}\" />\n";
    const auto selected_end = definitions.size();
    definitions += "<!--" + std::string(5000, 'p') + "-->\n";
    const std::string first = "<RESTQuery id=\"First\"\n query=\"/first\" body=\"{{ requestPayload }}\" />\n";
    const std::string second = "<RESTQuery id=\"Second\" query=\"/second\" />\n";
    definitions += first + second + "</GlobalFunctions>\n";
    declarations.write(file, definitions);
    declarations.publish();
    RetrievalSession declaration_session(declarations.options, RetrievalSessionOpenMode::verified_snapshot);
    const auto declared = collect_source_context(declarations.options, declaration_session.freshness().snapshot_id,
        Json::array({candidate(file, definitions, 0, selected_end)}), {{file, fnv1a64(definitions)}});
    expect(declared.at("bodies").size() == 3 && declared.at("bodies")[1].at("text") == first &&
           declared.at("bodies")[2].at("text") == second, "distinct same-file targets survive path deduplication");
    expect(declared.at("bodies")[1].at("range_origin") == "rsx-opening-tag" &&
           declared.at("bodies")[1].at("byte_start").get<std::size_t>() > 4096 &&
           declared.at("collection_complete") == true, "bounded declaration from an oversized file");
    const Json legacy = {{"path", file}, {"line", 2}, {"kind", "source-reference"}, {"target", "First"},
        {"resolved_path", file}, {"status", "resolved"}, {"text", "First"}};
    expect(parse_link_row(legacy.dump()).target_start_line == 0, "old graph rows have no invented target range");

    auto valid = legacy;
    valid.update({{"target_start_line", 4}, {"target_end_line", 5}, {"target_range_origin", "rsx-opening-tag"}});
    expect(parse_link_row(valid.dump()).target_end_line == 5, "target range round trip");
    for (const auto& invalid : Json::array({Json{{"target_end_line", 0}}, Json{{"target_start_line", "4"}},
        Json{{"target_start_line", nullptr}}, Json{{"target_range_origin", "guessed"}}, Json{{"status", "ambiguous"}}})) {
        auto corrupt = valid;
        corrupt.update(invalid);
        rejected([&] { (void)parse_link_row(corrupt.dump()); }, "index-corrupt");
    }

    Fixture java(parent);
    java.options.profile.source_fact_extensions = {".java"};
    const std::string consumer = "import types.Needed;\nclass Consumer {}\n";
    const std::string needed = "public class Needed { public int value() { return 7; } }\n";
    const std::string package = "package types;\n";
    const std::string types = package + needed + "/*" + std::string(5000, 'p') + "*/\nclass OtherType {}\n";
    java.write("src/Consumer.java", consumer);
    java.write("src/Needed.java", types);
    java.write("src/OtherConsumer.java", "import types.OtherType;\nclass OtherConsumer {}\n");
    java.publish();
    RetrievalSession java_session(java.options, RetrievalSessionOpenMode::verified_snapshot);
    const auto java_context = collect_source_context(java.options, java_session.freshness().snapshot_id,
        Json::array({candidate("src/Consumer.java", consumer, 0, consumer.size())}),
        {{"src/Consumer.java", fnv1a64(consumer)}, {"src/Needed.java", fnv1a64(types)}});
    expect(java_context.at("bodies").size() == 2 && java_context.at("bodies")[1].at("text") == needed &&
           java_context.at("bodies")[1].at("range_origin") == "syntax-declaration", "same collector reads Java AST declaration ranges");
    SourceDiscoveryIndex usage_index(java.options);
    for (const auto* query : {"Who uses the Needed type?", "Where is the Needed class used?"}) {
        const auto result = usage_index.context(java.options, query);
        const auto& links = result.at("context").at("relations");
        expect(std::any_of(links.begin(), links.end(), [](const Json& edge) {
            return edge.at("direction") == "incoming" && edge.at("path") == "src/Consumer.java" &&
                   edge.at("source_line") == 1 && edge.at("target_path") == "src/Needed.java";
        }), "usage query includes the verified import site");
    }
    const auto usage_context = collect_source_context(java.options, java_session.freshness().snapshot_id,
        Json::array({candidate("src/Needed.java", types, package.size(), package.size() + needed.size())}),
        {{"src/Needed.java", fnv1a64(types)}, {"src/Consumer.java", fnv1a64(consumer)}}, std::vector<std::string>{});
    const auto& use = usage_context.at("bodies").at(1);
    expect(usage_context.at("relations").size() == 1 && use.at("path") == "src/Consumer.java" &&
           use.at("range_origin") == "declared-reference-site" && use.at("start_line") == 1 &&
           use.at("text") == "import types.Needed;\n", "incoming ranges exclude unrelated declarations in the same file");
}

void incremental_cache_checks(const fs::path& parent) {
    Fixture fixture(parent);
    const auto directory = fs::absolute(fixture.base / "pages");
    SourceCache slot(directory, "acc1234500010002");
    const std::string original(1024 * 1024 + 4096, 'a');
    auto edited = original;
    for (const auto offset : {0, 4095, 65535, 65536, 1024 * 1024 + 4095}) edited[offset] = 'z';
    slot.save(original);
    SourceCache::Update stats;
    const auto publish = [&](std::string_view bytes) {
        slot.save_image(bytes.size(), [&](const auto& write) { write(bytes); }, &stats);
        expect(stats.image_bytes == bytes.size() && stats.retained_bytes <= stats.image_bytes &&
               slot.load() == bytes, "incremental image differs from full bytes");
    };
    rejected([&] { slot.save_image(edited.size(), [&](const auto& write) {
        write(std::string_view(edited).substr(0, 65536));
    }, &stats); });
    expect(slot.load() == original && !stats.image_bytes, "short update replaced the previous cache");
#ifndef _WIN32
    std::ifstream prior(directory / "acc1234500010002.sqlite", std::ios::binary);
#endif
    publish(edited);
#ifndef _WIN32
    std::string retained_image(original.size(), '\0');
    expect(prior.read(retained_image.data(), static_cast<std::streamsize>(retained_image.size())) &&
           retained_image == original, "publication modified bytes visible to an existing reader");
    prior.close();
#endif
    expect(!stats.retained_bytes || stats.retained_bytes == edited.size() - 4 * 4096,
           "retained page count includes a modified page");
    const auto retained = stats.retained_bytes;
    publish(edited);
    if (retained) expect(stats.retained_bytes == edited.size(), "identical cache was rewritten");
    slot.save_image(original.size(), [&](const auto& write) {
        write(std::string_view(original).substr(0, 3));
        write(std::string_view(original).substr(3, 65536));
        write(std::string_view(original).substr(65539));
    }, &stats);
    expect(slot.load() == original, "unaligned producer changed page contents");
    publish(original + "longer");
    expect(!stats.retained_bytes, "resized image kept pages");
    publish("short");
    expect(!stats.retained_bytes, "small replacement retained old bytes");
}

std::string check_report(sqlite3* db, const char* pragma) {
    sqlite3_stmt* raw = nullptr;
    const auto prepared = sqlite3_prepare_v2(db, pragma, -1, &raw, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> row(raw, sqlite3_finalize);
    expect(prepared == SQLITE_OK && sqlite3_step(raw) == SQLITE_ROW && sqlite3_column_type(raw, 0) == SQLITE_TEXT,
           "SQLite integrity report missing");
    const std::string report(reinterpret_cast<const char*>(sqlite3_column_text(raw, 0)));
    expect(sqlite3_step(raw) == SQLITE_DONE, "unexpected SQLite integrity result");
    return report;
}

void detached_reader_checks(const fs::path& parent) {
    Fixture f(parent);
    const auto folder = fs::absolute(f.base / "detached");
    const std::string key = "ace1234500010001";
    auto deadline = SteadyClock::now() + std::chrono::seconds(30);
    std::optional<SourceCache::ReaderImage> image;
    {
        SourceCache cache(folder, key);
        sqlite3* raw = nullptr;
        const auto opened = sqlite3_open("", &raw);
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> writer(raw, sqlite3_close);
        expect(opened == SQLITE_OK && set_source_sql_limits(raw), "private writer");
        expect(sqlite3_exec(raw,
            "PRAGMA page_size=4096; CREATE VIRTUAL TABLE chunks USING fts5(body);"
            "INSERT INTO chunks VALUES('independentReader');"
            "CREATE TABLE records(data BLOB);"
            "WITH RECURSIVE seq(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM seq WHERE n<1100)"
            " INSERT INTO records SELECT zeroblob(8192) FROM seq;",
            nullptr, nullptr, nullptr) == SQLITE_OK, "large image for the detached reader");
        save_source_cache(raw, cache, deadline, nullptr);
        expect(fs::file_size(folder / (key + ".sqlite")) >= 8 * 1024 * 1024, "small reader image fixture");
        expect(!cache.clone_for_reader(SteadyClock::now()), "expired clone began work");
        image = cache.clone_for_reader(deadline);
        if (!image) {
            // Exercise the exact same SQLite adapter even on a filesystem
            // without a native clone operation.
            auto bytes = std::make_shared<std::string>(cache.load().value());
            image = SourceCache::ReaderImage{bytes->size(), [bytes](std::size_t at, std::span<char> out) {
                expect(bytes->copy(out.data(), out.size(), at) == out.size(), "short fixture read");
            }};
        }
    }
    auto db = open_reader_image(std::move(*image));
    expect(db && set_source_sql_limits(db.get()), "detached database open");
    set_sql_deadline(db.get(), deadline);
    // Mutate the very same inode first. Holding a descriptor for the
    // published file would survive a rename but fail this check.
    fs::resize_file(folder / (key + ".sqlite"), 0);
    {
        SourceCache replacement(folder, key);
        replacement.save("next publication");
    }
    const auto sql = [&](const char* text) { return sqlite3_exec(db.get(), text, nullptr, nullptr, nullptr); };
    expect(sqlite3_db_readonly(db.get(), "main") == 1 && check_report(db.get(), "PRAGMA main.quick_check(1)") == "ok",
           "detached main must pass the full check in read-only mode");
    expect(sql("PRAGMA temp_store=FILE; PRAGMA temp.cache_size=-32;"
               "CREATE VIRTUAL TABLE temp.route_fragments USING fts5(body);"
               "BEGIN; INSERT INTO temp.route_fragments VALUES('ephemeral'); ROLLBACK;"
               "CREATE TEMP TABLE spill(data BLOB); INSERT INTO spill SELECT data FROM main.records;") == SQLITE_OK,
           "detached reader lost integrity checking, temporary FTS or file spill");
    expect(sql("INSERT INTO chunks VALUES('unexpected')") == SQLITE_READONLY,
           "a detached connection wrote to the main database");
    sqlite3_db_release_memory(db.get());
    sqlite3_stmt* statement = nullptr;
    const auto prepared = sqlite3_prepare_v2(db.get(),
        "SELECT (SELECT count(*) FROM chunks WHERE chunks MATCH 'independentReader'),"
        " (SELECT count(*) FROM chunks), (SELECT count(*) FROM temp.route_fragments),"
        " (SELECT count(*) FROM temp.spill)", -1, &statement, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> row(statement, sqlite3_finalize);
    expect(prepared == SQLITE_OK && sqlite3_step(statement) == SQLITE_ROW &&
           sqlite3_column_int(statement, 0) == 1 && sqlite3_column_int(statement, 1) == 1 &&
           sqlite3_column_int(statement, 2) == 0 && sqlite3_column_int(statement, 3) == 1100,
           "detached reader did not retain the original image");
    expect(SourceCache(folder, key).load() == "next publication", "reader changed the replacement");
}

void streamed_cache_checks(const fs::path& parent) {
    Fixture f(parent);
    SourceCache slot(fs::absolute(f.base / "streamed"), "acc1234500010001");
    sqlite3* raw = nullptr;
    const auto opened = sqlite3_open(":memory:", &raw);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    expect(opened == SQLITE_OK && sqlite3_db_config(raw, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) == SQLITE_OK,
           "private SQLite fixture");
    expect(sqlite3_exec(raw, "PRAGMA page_size=4096; CREATE TABLE records(data BLOB);"
                            "INSERT INTO records VALUES(randomblob(2234567));"
                            "CREATE TEMP TABLE scratch(data TEXT); INSERT INTO scratch VALUES('never publish');",
                        nullptr, nullptr, nullptr) == SQLITE_OK, "multi-block cache setup");
    sqlite3_int64 size = 0;
    std::unique_ptr<unsigned char, decltype(&sqlite3_free)> bytes(sqlite3_serialize(raw, "main", &size, 0), sqlite3_free);
    expect(bytes && size > 2 * 1024 * 1024 && size % (1024 * 1024), "cache needs a partial last block");
    const std::string expected(reinterpret_cast<const char*>(bytes.get()), static_cast<std::size_t>(size));
    const IncrementalSources::Hash hash = [](const std::string& b) { return fnv1a64(b); };
    const auto deadline = SteadyClock::now() + std::chrono::seconds(30);
    const auto want = source_image_seal(hash, expected.size(), [&](std::size_t at, std::span<char> block) {
        expected.copy(block.data(), block.size(), at);
    });
    expect(save_source_cache(raw, slot, deadline, &hash) == want && slot.load() == expected,
           "streamed page bytes or ordered seal changed");
    expect(!slot.clone_for_reader(deadline), "small image bypassed the ordinary SQLite copy");
    {
        sqlite3* copy = nullptr;
        const auto status = sqlite3_open(":memory:", &copy);
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> private_copy(copy, sqlite3_close);
        expect(status == SQLITE_OK, "open cache copy fixture");
        bool verified = false;
        const auto expired = copy_source_cache(slot, copy, SteadyClock::now(),
            [&](std::size_t, const auto&) { verified = true; return true; });
        expect(expired == SourceCacheCopy::expired && !verified && slot.load() == expected,
               "expired cache copy must not start work or invalidate the published image");
        expect(copy_source_cache(slot, copy, deadline, [](std::size_t, const auto&) { return false; }) ==
                   SourceCacheCopy::invalid && copy_source_cache(slot, copy, deadline) == SourceCacheCopy::copied,
               "an invalid cache proof and a fresh copy must remain distinct from timeout");
    }
    rejected([&] { slot.save_image(4, [](const auto& write) { write("abc"); }); });
    rejected([&] { slot.save_image(4, [](const auto& write) { write("ab"); write("cde"); }); });
    rejected([&] { slot.save_image(SourceCache::maximum_bytes + 1, [](const auto&) {}); });
    rejected([&] { save_source_cache(raw, slot, SteadyClock::now(), &hash); }, "source-discovery-timeout");
    // A real missing table is a cache error. Only interruption by the
    // private progress handler should become a timeout.
    rejected([&] { source_record_mode(raw); }, "source-cache-records");
    expect(sqlite3_exec(raw, "CREATE TEMP TABLE cache_meta(id INTEGER PRIMARY KEY, payload BLOB)",
                        nullptr, nullptr, nullptr) == SQLITE_OK, "interruptible cache metadata");
    sqlite3_stmt* insert = nullptr;
    const auto prepared = sqlite3_prepare_v2(raw, "INSERT INTO cache_meta VALUES(1, NULL)", -1, &insert, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> row(insert, sqlite3_finalize);
    expect(prepared == SQLITE_OK, "interruptible cache insert");
    sqlite3_progress_handler(raw, 1, [](void*) { return 1; }, nullptr);
    rejected([&] { source_sql_step(row.get(), "source indexing"); }, "source-discovery-timeout");
    rejected([&] { source_record_mode(raw); }, "source-discovery-timeout");
    rejected([&] { save_source_cache(raw, slot, deadline, &hash); }, "source-discovery-timeout");
    sqlite3_progress_handler(raw, 0, nullptr, nullptr);
    expect(sqlite3_reset(row.get()) == SQLITE_INTERRUPT && !source_record_mode(raw) && slot.load() == expected,
           "interruption changed the committed source image");
    expect(source_sql_step(row.get(), "source indexing") == SQLITE_DONE && sqlite3_reset(row.get()) == SQLITE_OK &&
           source_sql_step(row.get(), "source indexing") == SQLITE_CONSTRAINT, "SQL constraint hidden by timeout");
    row.reset();
    const IncrementalSources::Hash fail_second = [calls = 0](const std::string& b) mutable {
        if (++calls == 2) throw CliError("seal-interrupted", "test", "Interrupted digest", 1, false, "Retry.");
        return fnv1a64(b);
    };
    const auto interrupted = fail_second;
    rejected([&] { save_source_cache(raw, slot, deadline, &fail_second); }, "seal-interrupted");
    expect(slot.load() == expected, "partial cache replaced the last complete image");
    auto altered = expected;
    altered[8192] ^= 1;
    slot.save(altered);
    SourceCache::Update update;
    rejected([&] { save_source_cache(raw, slot, deadline, &interrupted, &update); }, "seal-interrupted");
    expect(!update.image_bytes && slot.load() == altered, "cancelled update committed a partial clone");
    expect(save_source_cache(raw, slot, deadline, &hash, &update) == want && slot.load() == expected,
           "incremental publish trusted previous bytes or changed the seal");
    expect(save_source_cache(raw, slot, deadline, nullptr).empty() && slot.load() == expected,
           "recovery or unsealed image differs from SQLite serialization");
}

void disk_checks(const fs::path& parent) {
    Fixture f(parent);
    f.write("src/live.sql", "SELECT persistentNeedle;\n");
    f.publish();
    const auto cache = fs::absolute(f.base / "cache");
    const auto baseline = discover_source_candidates(f.options, {"persistentNeedle"});
    {
        SourceDiscoveryIndex first(f.options, cache);
        const auto result = first.query(f.options, {"persistentNeedle"});
        expect(result.at("cache").at("status") == "created", "first cache creation");
        expect(result.at("results")[0].at("candidates") == baseline.at("results")[0].at("candidates"), "disk cold parity");
    }
    fs::path database;
    for (const auto& file : fs::directory_iterator(cache))
        if (file.path().extension() == ".sqlite") database = file.path();
    expect(!database.empty(), "SQLite artifact exists");
    const auto before = read_file(database);
    expect(before.starts_with("SQLite format 3"), "native SQLite artifact");
    {
        SourceDiscoveryIndex reopened(f.options, cache);
        const auto result = reopened.query(f.options, {"persistentNeedle"});
        expect(result.at("cache").at("status") == "restored", "restart restores index");
        expect(result.at("reuse").at("index_builds") == 0, "restoration does not claim a source rebuild");
        expect(result.at("results")[0].at("candidates") == baseline.at("results")[0].at("candidates"), "restored parity");
        expect(read_file(database) == before, "queries never persist query text");
    }
    {
        // Alter just the stored text, keeping SQLite's B-tree, row IDs,
        // lengths, metadata and FTS postings intact. A page-only check passes.
        auto bytes = std::make_shared<std::string>(before);
        const auto term = bytes->find("persistentNeedle");
        expect(term != std::string::npos, "missing FTS content fixture");
        bytes->replace(term, 16, "persistentThread");
        expect(bytes->size() == before.size(), "corruption changed image length");
        auto probe = open_reader_image({bytes->size(), [bytes](std::size_t at, std::span<char> out) {
            expect(bytes->copy(out.data(), out.size(), at) == out.size(), "short FTS fixture read");
        }});
        expect(probe && set_source_sql_limits(probe.get()) && sqlite3_db_readonly(probe.get(), "main") == 1,
               "read-only FTS probe unavailable");
        expect(check_report(probe.get(), "PRAGMA main.quick_check(chunks_content)") == "ok" &&
               check_report(probe.get(), "PRAGMA main.quick_check(1)") != "ok",
               "whole-database check must reject inconsistent postings even when the content table is healthy");
        SourceCache damaged(cache, database.stem().string());
        damaged.save(*bytes);
    }
    {
        SourceDiscoveryIndex repaired(f.options, cache);
        const auto result = repaired.query(f.options, {"persistentNeedle"});
        expect(result.at("cache").at("status") == "rebuilt" &&
               result.at("results")[0].at("candidates") == baseline.at("results")[0].at("candidates"),
               "inconsistent FTS content was served or its verified reconstruction changed the result");
    }
    {
        SourceCache old_format(cache, database.stem().string());
        const auto saved = old_format.load();
        if (!saved) throw std::runtime_error("expected cache artifact");
        auto bytes = *saved;
        const auto format = bytes.find(SourceCache::format);
        expect(format != std::string::npos, "cache format is bound");
        bytes.replace(format, std::string_view(SourceCache::format).size(), "shin.source-cache.v3");
        old_format.save(bytes);
    }
    {
        SourceDiscoveryIndex upgraded(f.options, cache);
        expect(upgraded.query(f.options, {"persistentNeedle"}).at("cache").at("status") == "rebuilt",
               "old projection cache is never reused");
    }
    {
        SourceCache damaged(cache, database.stem().string());
        damaged.save(std::string(8 * 1024 * 1024, '!'));
    }
    {
        SourceDiscoveryIndex repaired(f.options, cache);
        const auto result = repaired.query(f.options, {"persistentNeedle"});
        expect(result.at("cache").at("status") == "rebuilt" &&
               result.at("results")[0].at("candidates") == baseline.at("results")[0].at("candidates"),
               "invalid large image must take the verified rebuild path");
    }
    { std::ofstream corrupt(database, std::ios::trunc); corrupt << "interrupted artifact"; }
    {
        SourceDiscoveryIndex repaired(f.options, cache);
        expect(repaired.query(f.options, {"persistentNeedle"}).at("cache").at("status") == "rebuilt", "corruption rebuilds");
    }
#ifndef _WIN32
    {
        SourceCache slot(cache, database.stem().string());
        rejected([&] {
            slot.read_image([&](std::size_t size, const SourceCache::ReadRange& read) {
                expect(size > 0, "opened cache has content");
                char byte{};
                read(size - 1, {&byte, 1});
                std::ofstream edit(database, std::ios::binary | std::ios::app);
                edit.put('\0'); // Simulate an external writer ignoring the cache lock.
            });
        }, "source-cache-file-changed");
        slot.save(before);
    }
#endif
    f.write("src/live.sql", "SELECT freshGenerationNeedle;\n");
    rejected([&] { SourceDiscoveryIndex stale(f.options, cache); });
    f.publish();
    {
        SourceDiscoveryIndex refreshed(f.options, cache);
        const auto result = refreshed.query(f.options, {"freshGenerationNeedle"});
        expect(result.at("cache").at("status") == "rebuilt" &&
                result.at("results")[0].at("candidates").size() == 1, "generation replacement");
    }
    expect(std::count_if(fs::directory_iterator(cache), fs::directory_iterator{}, [](const auto& entry) {
        return entry.path().extension() == ".sqlite";
    }) == 1, "one generation per binding");
#ifdef _WIN32
    fixture_private_acl(database, true);
#else
    fs::permissions(database, fs::perms::group_read, fs::perm_options::add);
#endif
    rejected([&] { SourceDiscoveryIndex unsafe(f.options, cache); }, "source-cache-unsafe-file");
#ifdef _WIN32
    fixture_private_acl(database);
#else
    fs::permissions(database, fs::perms::group_read, fs::perm_options::remove);
#endif
    const auto displaced = database.string() + ".original";
    fs::rename(database, displaced);
    fs::create_symlink(displaced, database);
    rejected([&] { SourceDiscoveryIndex unsafe(f.options, cache); });
    fs::remove(database);
    fs::create_hard_link(displaced, database);
    rejected([&] { SourceDiscoveryIndex unsafe(f.options, cache); }, "source-cache-unsafe-file");
    fs::remove(database);
    fs::rename(displaced, database);
    const std::string key = database.stem().string();
    const auto missing = cache / "unpublished";
    rejected([&] { SourceCache absent(missing, key, SourceCache::Open::existing); },
             "source-cache-invalid-directory");
    expect(!fs::exists(missing), "cache preloading created an absent directory");
    {
        SourceCache held(cache, key);
        rejected([&] { SourceCache collision(cache, key); }, "source-cache-busy");
    }
    const auto pending = cache / (key + ".pending");
    { std::ofstream partial(pending); partial << "partial"; }
#ifdef _WIN32
    fixture_private_acl(pending);
#else
    fs::permissions(pending, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
#endif
    {
        SourceCache pinned(cache, key, SourceCache::Open::existing);
        rejected([&] { pinned.save("uncommitted"); }, "source-cache-io");
        expect(fs::exists(pending), "speculative reader recovered a writer's pending image");
    }
    {
        SourceDiscoveryIndex recovered(f.options, cache);
        expect(!fs::exists(pending), "interrupted pending reclaimed");
        expect(recovered.query(f.options, {"freshGenerationNeedle"}).at("cache").at("status") == "restored", "old publication survives interruption");
    }
#ifdef _WIN32
    fixture_private_acl(cache, true);
#else
    fs::permissions(cache, fs::perms::group_read, fs::perm_options::add);
#endif
    rejected([&] { SourceDiscoveryIndex unsafe(f.options, cache); }, "source-cache-invalid-directory");
}
void prepared_cache_checks(const fs::path& parent) {
    for (const std::string change : {"candidate", "quiet", "unavailable", "dirty", "bytes", "membership", "link", "profile",
                                     "ignore", "output", "after-write", "total-limit", "file-limit"}) {
        Fixture f(parent);
        auto& options = f.options;
        options.profile_dir = fs::absolute(f.base / "profiles");
        fs::create_directories(options.profile_dir);
        const auto profile = options.profile_dir / "automatic-fixture.json";
        {
            std::ofstream stream(profile);
            stream << Json{{"schemaVersion", "shin.profile.v1"}, {"id", "automatic-fixture"},
                {"sourceLabel", "Automatic fixture"}, {"automaticProjectFiles", true}, {"bootstrapOnly", true},
                {"sourceFactRoots", {"."}}, {"sourceFactExtractors", {"language"}},
                {"sourceFactMaxFiles", 100}, {"sourceFactMaxFileBytes", 65536}}.dump();
        }
        options.profile = make_profile("automatic-fixture", options.profile_dir);
        f.write("README.md", "# Example\n\n[asset](target.bin)\n");
        f.write("target.bin", "asset");
        f.write("src/action.js", "export const bootstrapWitness = 33;\n");
        f.publish();
        const auto lock = lock_index_for_read(options.out_root);
        const auto cache = fs::absolute(f.base / "prepared-cache");
        bool injected = false;
        std::function<bool()> watch;
        if (change != "unavailable") watch = [&] {
            if (change == "after-write" && !injected && fs::exists(cache)) {
                for (const auto& entry : fs::directory_iterator(cache)) {
                    if (entry.path().extension() != ".sqlite") continue;
                    f.write("src/late.js", "export const late = 1;\n");
                    injected = true;
                    break;
                }
            }
            // Even a missed event must not authorize stale content.
            return change != "dirty";
        };
        options.generation_admission = GenerationAdmission::reuse(options, generation_fingerprint(options), nullptr, watch);
        expect(bool(options.generation_admission), "missing bootstrap admission");
        if (change == "candidate") {
            unsigned checks = 0;
            const auto confirmed = [&] { ++checks; return true; };
            auto candidate = options;
            candidate.incremental_sources = std::make_shared<IncrementalSources>(
                [](const std::string& text) { return fnv1a64(text); });
            // A regular admission or a persistent cache cannot borrow this probe.
            rejected([&] { SourceDiscoveryIndex invalid(candidate, {}, nullptr, confirmed); });
            candidate.generation_admission = GenerationAdmission::reuse(candidate,
                generation_fingerprint(candidate), nullptr, [] { return false; }, true);
            rejected([&] { SourceDiscoveryIndex invalid(candidate, cache, nullptr, confirmed); },
                     "source-discovery-invalid-binding");
            rejected([&] { SourceDiscoveryIndex invalid(candidate, {}, candidate.generation_admission.get(), confirmed); },
                     "source-discovery-invalid-binding");
            expect(checks == 0 && !fs::exists(cache), "invalid preparation consumed a candidate hint");
            SourceDiscoveryIndex denied(candidate, {}, nullptr, [] { return false; });
            expect(denied.preparation_metrics().at("membership_walks") == 2, "denied probes skipped full selection");
            SourceDiscoveryIndex prepared(candidate, {}, nullptr, confirmed);
            expect(checks == 2 && prepared.preparation_metrics().at("membership_walks") == 0,
                   "cache build did not check membership independently at both ends");
            f.write("src/unobserved.js", "export const newMember = 1;\n");
            rejected([&] { (void)prepared.query(candidate, {"bootstrapWitness"}); });
            rejected([&] { candidate.generation_admission->verify_content(candidate); });
            expect(checks == 2, "candidate hint escaped into a query or final verification");
            continue;
        }
        SourceDiscoveryIndex prepared(options, {}, options.generation_admission.get());
        SnapshotLoadLimits limits;
        if (change == "quiet" || change == "unavailable" || change == "dirty") {
            const auto expected = prepared.query(options, {"bootstrapWitness"}).at("results")[0].at("candidates");
            prepared.persist_prepared_cache(cache, limits);
            rejected([&] { prepared.persist_prepared_cache(cache, limits); }, "source-cache-already-persisted");
            SourceDiscoveryIndex restored(options, cache);
            const auto actual = restored.query(options, {"bootstrapWitness"});
            expect(actual.at("cache").at("status") == "restored" && !expected.empty() &&
                   actual.at("results")[0].at("candidates") == expected,
                   "fresh image must restore the exact prepared results");
            continue;
        }
        if (change == "membership") f.write("src/added.js", "export const added = 1;\n");
        if (change == "link") fs::remove(options.root / "target.bin");
        if (change == "ignore") f.write("src/.gitignore", "action.js\n");
        if (change == "total-limit") limits.maximum_payload_bytes = 16;
        if (change == "file-limit") limits.maximum_file_bytes = 16;
        if (change == "bytes" || change == "profile" || change == "output") {
            const auto file = change == "bytes" ? options.root / "src/action.js" :
                change == "profile" ? profile : options.out_root / kGeneratedDir / "documents.jsonl";
            const auto mtime = fs::last_write_time(file);
            auto body = read_file(file);
            body.at(0) = 'X';
            { std::ofstream out(file, std::ios::binary | std::ios::trunc); out << body; }
            fs::last_write_time(file, mtime);
        }
        rejected([&] { prepared.persist_prepared_cache(cache, limits); },
                 change.ends_with("-limit") ? "snapshot-memory-budget-exceeded" : "");
        if (change == "after-write") {
            expect(injected, "closing verification must inspect the committed cache");
            rejected([&] { (void)prepared.query(options, {"bootstrapWitness"}); }, "source-discovery-invalidated");
        } else expect(!fs::exists(cache), "failed verification must not start the write");
    }
}

void automatic_copy_checks(const fs::path& parent) {
    for (const std::string change : {"current", "serial", "unwatched", "size", "file-size", "candidate",
                                    "destination", "membership", "ignore", "dependency", "source",
                                    "during-write", "late-output", "late-source"}) {
        Fixture f(parent);
        auto& target = f.options;
        target.profile_dir = fs::absolute(f.base / "profiles");
        fs::create_directories(target.profile_dir);
        {
            std::ofstream stream(target.profile_dir / "auto-transfer.json");
            stream << Json{{"schemaVersion", "shin.profile.v1"}, {"id", "auto-transfer"},
                {"sourceLabel", "Automatic transfer"}, {"automaticProjectFiles", true}, {"bootstrapOnly", true},
                {"sourceFactRoots", {"."}}, {"sourceFactExtractors", {"language"}},
                {"sourceFactMaxFiles", 100}, {"sourceFactMaxFileBytes", 65536}}.dump();
        }
        target.profile = make_profile("auto-transfer", target.profile_dir);
        f.write("README.md", "# Transfer\n\n[asset](asset.bin)\n");
        f.write("asset.bin", std::string(8, '\0'));
        f.write("value.cpp", "int transferExample() { return 17; }\n");
        f.publish();
        auto source = target;
        source.out_root = fs::absolute(f.base / "candidate");
        const auto rendered = generate_outputs(source.profile, source.root);
        shin::generated_io::publish_snapshot(source.out_root, kGeneratedDir, rendered.files);
        const auto left = lock_index_for_read(source.out_root);
        const auto right = lock_index_for_read(target.out_root);
        const auto cache = fs::absolute(f.base / "private-cache");
        const auto replace_byte = [](const fs::path& path) {
            auto bytes = read_file(path);
            const auto stamp = fs::last_write_time(path);
            bytes.at(0) ^= 1;
            { std::ofstream out(path, std::ios::binary); out << bytes; }
            fs::last_write_time(path, stamp);
        };
        const bool late = change == "during-write" || change == "late-output" || change == "late-source";
        bool injected = false;
        const auto watch = [&] {
            if (late && !injected && fs::exists(cache)) {
                for (const auto& entry : fs::directory_iterator(cache)) {
                    if (entry.path().extension() != ".sqlite") continue;
                    if (change == "late-output") replace_byte(target.out_root / kGeneratedDir / "documents.jsonl");
                    else if (change == "late-source") replace_byte(target.root / "value.cpp");
                    else f.write("added.cpp", "int lateMember();\n");
                    injected = true;
                    break;
                }
            }
            return change != "unwatched";
        };
        source.generation_admission = GenerationAdmission::reuse(source, generation_fingerprint(source), nullptr, watch);
        SourceDiscoveryIndex prepared(source);
        const auto id = fnv1a64(rendered.files.at((kGeneratedDir / "manifest.json").generic_string()));
        if (change == "candidate") replace_byte(source.out_root / kGeneratedDir / "documents.jsonl");
        if (change == "destination") replace_byte(target.out_root / kGeneratedDir / "facts.jsonl");
        if (change == "membership") f.write("added.cpp", "int added();\n");
        if (change == "ignore") f.write(".shinignore", "not-present.cpp\n");
        if (change == "dependency") fs::remove(target.root / "asset.bin");
        if (change == "source") replace_byte(target.root / "value.cpp");
        SnapshotLoadLimits limits;
        if (change == "size") limits.maximum_payload_bytes = rendered.generated_bytes - 1;
        if (change == "file-size") limits.maximum_file_bytes = 8;
        PublicationObservation observation;
        const ScopedWorkerLimit workers(change == "serial" ? 1 : 4);
        const auto transfer = [&] {
            return prepared.persist_published_copy(target, id, limits, cache, observation);
        };
        if (change == "current" || change == "serial" || change == "unwatched") {
            const auto proof = transfer();
            const auto metrics = prepared.preparation_metrics();
            expect(proof && observation.snapshot.snapshot_id == id && metrics.at("transfer_walks") == 4 &&
                   metrics.at("transfer_joint_bytes") == rendered.generated_bytes &&
                   metrics.at("transfer_load_ms") <= metrics.at("transfer_before_ms") &&
                   metrics.at("transfer_bind_ms") <= metrics.at("transfer_before_ms") &&
                   bool(observation.sources) == (change != "unwatched"), "incorrect joined publication proof");
            proof->verify_content(target);
        } else {
            rejected(transfer);
            expect(injected == late && (late || !fs::exists(cache)) && !observation.sources &&
                   observation.snapshot.snapshot_id.empty(), "failed transfer exposed a partial publication proof");
        }
    }
}

void published_cache_transfer_checks(const fs::path& parent) {
    automatic_copy_checks(parent);
    const auto configure_admission_profile = [](Fixture& fixture) {
        fixture.options.profile_dir = fs::absolute(fixture.base / "profiles");
        fs::create_directories(fixture.options.profile_dir);
        const auto profile_path = fixture.options.profile_dir / "source-discovery-fixture.json";
        const Json profile = {{"schemaVersion", "shin.profile.v1"}, {"document", "fixture"},
            {"status", "active"}, {"summary", "source discovery admission fixture"},
            {"id", "source-discovery-fixture"}, {"sourceLabel", "source discovery fixture"},
            {"rootFiles", {"README.md"}}, {"sourceFactRoots", {"src"}},
            {"sourceFactExtensions", {".sql"}}, {"sourceFactExtractors", {"language"}}};
        std::ofstream stream(profile_path);
        stream << profile.dump();
        stream.close();
        expect(!stream.fail(), "write admission profile");
        fixture.options.profile = make_profile("source-discovery-fixture", fixture.options.profile_dir);
    };

    Fixture f(parent);
    configure_admission_profile(f);
    const std::string content = "SELECT transferredPublicationNeedle;\n";
    f.write("src/live.sql", content);
    f.publish();

    auto candidate = f.options;
    candidate.out_root = fs::absolute(f.base / "candidate-index");
    const auto generated = generate_outputs(candidate.profile, candidate.root);
    shin::generated_io::publish_snapshot(candidate.out_root, kGeneratedDir, generated.files);
    candidate.generation_admission = GenerationAdmission::reuse(candidate, generation_fingerprint(candidate));
    expect(bool(candidate.generation_admission), "candidate generation admission");
    auto published = f.options;
    published.generation_admission = candidate.generation_admission->published_copy(candidate, published);

    const auto cache = fs::absolute(f.base / "published-cache");
    SourceDiscoveryIndex prepared(candidate);
    const auto expected = prepared.query(candidate, {"transferredPublicationNeedle"});
    const std::string private_query = "neverPersistThisPrivateQuery731";
    (void)prepared.query(candidate, {private_query});
    const auto before = prepared.preparation_metrics();
    expect(before.at("index_builds") == 1 && before.at("files") == 1 &&
           before.at("source_bytes") == content.size() && before.at("chunks") > 0,
           "preparation metrics describe the actual source build");

    auto wrong_root = published;
    wrong_root.root = fs::absolute(f.base / "another-root");
    rejected([&] { prepared.persist_published_cache(wrong_root, cache); }, "source-discovery-binding-mismatch");
    auto wrong_profile = published;
    wrong_profile.profile.id += "-other";
    rejected([&] { prepared.persist_published_cache(wrong_profile, cache); }, "source-discovery-binding-mismatch");
    auto wrong_snapshot = published;
    wrong_snapshot.out_root = fs::absolute(f.base / "other-generation");
    wrong_snapshot.profile.default_topic = "different-fixture-topic";
    const auto other_generated = generate_outputs(wrong_snapshot.profile, wrong_snapshot.root);
    shin::generated_io::publish_snapshot(wrong_snapshot.out_root, kGeneratedDir, other_generated.files);
    wrong_snapshot.generation_admission = GenerationAdmission::reuse(
        wrong_snapshot, generation_fingerprint(wrong_snapshot));
    rejected([&] { prepared.persist_published_cache(wrong_snapshot, cache); }, "source-discovery-snapshot-changed");

    {
        auto candidate_lock = lock_index_for_read(candidate.out_root);
        auto published_lock = lock_index_for_read(published.out_root);
        prepared.persist_published_cache(published, cache);
    }
    for (const auto& file : fs::directory_iterator(cache)) {
        if (file.path().extension() != ".sqlite") continue;
        const auto bytes = read_file(file.path());
        expect(bytes.find(private_query) == std::string::npos &&
               bytes.find(to_lower(private_query)) == std::string::npos &&
               bytes.find("query_text") == std::string::npos && bytes.find("query_stems") == std::string::npos,
               "query text and normalization tables cannot enter a transferred cache");
    }
    const auto transferred = prepared.preparation_metrics();
    const auto check_transfer_phases = [](const Json& metrics) {
        const auto before = metrics.at("transfer_before_ms").get<double>();
        const auto after = metrics.at("transfer_after_ms").get<double>();
        expect(before >= 0 && after >= 0 && before + after == metrics.at("transfer_verify_ms").get<double>(),
               "cache write or unrelated work entered verification timings");
    };
    check_transfer_phases(transferred);
    expect(transferred.at("transfer_load_ms") == 0 && transferred.at("transfer_bind_ms") == 0 &&
           transferred.at("transfer_joint_bytes") == 0,
           "a previously bound destination inherited transfer setup work");
    expect(transferred.at("transfer_walks") == 4 &&
           transferred.at("transfer_inputs_ms") <= transferred.at("transfer_verify_ms"),
           "both byte passes require opening and closing input checks");
    expect(transferred.at("cache_status") == "persisted" && transferred.at("index_builds") == 1 &&
           transferred.at("persist_ms").is_number(), "transfer reports persistence without rebuilding");
    expect(transferred.at("transfer_ms").get<double>() >=
               transferred.at("transfer_verify_ms").get<double>() + transferred.at("transfer_snapshot_ms").get<double>() &&
           transferred.at("transfer_verify_ms").get<double>() >= 0 && transferred.at("transfer_snapshot_ms").get<double>() >= 0,
           "transfer components must fit the measured transfer interval");
    SourceDiscoveryIndex restored(published, cache);
    const auto actual = restored.query(published, {"transferredPublicationNeedle"});
    expect(actual.at("cache").at("status") == "restored" && actual.at("reuse").at("index_builds") == 0 &&
           actual.at("results")[0].at("candidates") == expected.at("results")[0].at("candidates"),
           "published cache restores with query parity");

    const auto snapshot = [](const auto& output) {
        return fnv1a64(output.files.at((kGeneratedDir / "manifest.json").generic_string()));
    };
    {
        auto candidate_lock = lock_index_for_read(candidate.out_root);
        auto published_lock = lock_index_for_read(published.out_root);
        SourceDiscoveryIndex staged(candidate);
        PublicationObservation closing;
        const auto directory = fs::absolute(f.base / "bound-cache");
        rejected([&] { staged.persist_published_copy(f.options, "wrong", {}, directory, closing); },
                 "source-discovery-snapshot-changed");
        expect(!fs::exists(directory), "wrong binding created a cache");
        const auto proof = staged.persist_published_copy(f.options, snapshot(generated), {}, directory, closing);
        const auto metrics = staged.preparation_metrics();
        check_transfer_phases(metrics);
        expect(metrics.at("transfer_load_ms").get<double>() > 0 && metrics.at("transfer_bind_ms").get<double>() > 0,
               "bound transfer did not measure the destination load and admission separately");
        expect(proof && closing.snapshot.snapshot_id == snapshot(generated) && metrics.at("transfer_joint_bytes") == 0 &&
               metrics.at("transfer_walks") == 4 &&
               metrics.at("transfer_inputs_ms") <= metrics.at("transfer_verify_ms"),
               "bound transfer lost a full input inventory");
        proof->verify_content(f.options);
    }

    // Each failure starts from fresh admissions so an earlier metadata change
    // cannot mask a missing source, profile, dependency or output fence.
    for (const auto* mutation : {"source", "membership", "link", "profile", "candidate-output", "published-output"}) {
        Fixture mutated(parent);
        configure_admission_profile(mutated);
        mutated.write("README.md", "# Transfer fixture\n\n[dependency](target.bin)\n");
        mutated.write("target.bin", "present");
        mutated.write("src/live.sql", content);
        mutated.publish();
        auto stale_candidate = mutated.options;
        stale_candidate.out_root = fs::absolute(mutated.base / "candidate-index");
        const auto stale_generated = generate_outputs(stale_candidate.profile, stale_candidate.root);
        shin::generated_io::publish_snapshot(stale_candidate.out_root, kGeneratedDir, stale_generated.files);
        stale_candidate.generation_admission = GenerationAdmission::reuse(stale_candidate,
            generation_fingerprint(stale_candidate));
        auto stale_published = mutated.options;
        stale_published.generation_admission = stale_candidate.generation_admission->published_copy(
            stale_candidate, stale_published);
        SourceDiscoveryIndex stale_prepared(stale_candidate);
        SourceDiscoveryIndex stale_bound(stale_candidate);
        const std::string change(mutation);
        if (change == "membership") mutated.write("src/added.sql", "SELECT added;\n");
        else if (change == "link") fs::remove(mutated.options.root / "target.bin");
        else {
            const auto path = change == "source" ? mutated.options.root / "src/live.sql" :
                change == "profile" ? fs::path(mutated.options.profile.config_source) :
                (change == "candidate-output" ? stale_candidate.out_root : stale_published.out_root) /
                    kGeneratedDir / "documents.jsonl";
            const auto mtime = fs::last_write_time(path);
            auto bytes = read_file(path);
            bytes.at(0) = bytes.at(0) == 'x' ? 'y' : 'x';
            { std::ofstream stream(path, std::ios::binary | std::ios::trunc); stream << bytes; }
            fs::last_write_time(path, mtime);
        }
        const auto refused_cache = fs::absolute(mutated.base / "published-cache");
        rejected([&] { stale_prepared.persist_published_cache(stale_published, refused_cache); });
        PublicationObservation closing;
        rejected([&] { stale_bound.persist_published_copy(mutated.options, snapshot(stale_generated), {},
                                                         refused_cache, closing); });
        expect(!closing.sources && closing.snapshot.snapshot_id.empty(), "refusal returned a publication");
        expect(!fs::exists(refused_cache), "changed closure persisted a source cache");
    }
}

void index_checks(const fs::path& parent) {
    automatic_freshness_checks(parent);
    automatic_source_checks(parent);
    structure_source_checks(parent);
    operation_checks(parent);
    java_mapping_markers();
    http_wrapper_checks();
    literal_method_checks();
    focused_contract_checks();
    receiver_boundary_checks(parent);
    java_local_budget_checks(parent);
    graph_storage_checks(parent);
    mixed_impact(parent);
    script_resolution_checks(parent);
    script_partial_checks(parent);
    script_usage_checks(parent);
    script_receiver_checks(parent);
    script_dispatch_checks(parent);
    script_reuse_checks(parent);
    generation_local_imports();
    module_impact(parent);
    jsx_controls(parent);
    source_language_relation_checks(parent);
    resident_checks(parent);
    snapshot_checks(parent);
    asserted_example_checks(parent);
    context_checks(parent);
    detached_reader_checks(parent);
    streamed_cache_checks(parent);
    incremental_cache_checks(parent);
    disk_checks(parent);
    prepared_cache_checks(parent);
    published_cache_transfer_checks(parent);
}
}  // namespace
}  // namespace shin::context

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[2]) == "--capacity") {
            shin::context::source_capacity_checks(argv[1]);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[2]) == "--large-automatic") {
            shin::context::large_automatic_source_checks(argv[1]);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[2]) == "--index") {
            shin::context::index_checks(argv[1]);
            return 0;
        }
        if (argc != 2 && !(argc == 3 && std::string_view(argv[2]) == "--search")) return 2;
        shin::context::check(argv[1]);
        shin::context::compound_identifier_checks(argv[1]);
        shin::context::natural_language_checks(argv[1]);
        shin::context::english_question_checks(argv[1]);
        shin::context::scoped_relation_checks(argv[1]);
        shin::context::compound_hint_checks(argv[1]);
        shin::context::call_path_checks(argv[1]);
        shin::context::call_owner_checks(argv[1]);
        shin::context::managed_member_paths(argv[1]);
        shin::context::c_call_path_checks(argv[1]);
        shin::context::call_vertex_checks(argv[1]);
        shin::context::cpp_default_checks(argv[1]);
        shin::context::cpp_reuse_checks(argv[1]);
        shin::context::native_header_checks(argv[1]);
        shin::context::passage_checks(argv[1]);
        shin::context::decision_window_checks(argv[1]);
        shin::context::decision_owner_checks(argv[1]);
        shin::context::decision_site_checks(argv[1]);
        shin::context::decision_inventory_checks(argv[1]);
        shin::context::chunk_score_checks();
        shin::context::posting_window_checks();
        shin::context::lexical_window_checks(argv[1]);
        shin::context::script_passage_checks(argv[1]);
        shin::context::named_invocation_checks();
        shin::context::python_operation_checks(argv[1]);
        shin::context::python_cache_checks();
        shin::context::member_window_checks(argv[1]);
        shin::context::terminology_checks(argv[1]);
        shin::context::local_terminology_checks(argv[1]);
        shin::context::vocabulary_checks(argv[1]);
        shin::context::project_terminology_checks(argv[1]);
        shin::context::python_implementation_checks(argv[1]);
        shin::context::compound_subject_checks(argv[1]);
        shin::context::documented_boundary_checks(argv[1]);
        shin::context::glossary_checks(argv[1]);
        shin::context::behavior_checks(argv[1]);
        shin::context::behavior_subject_checks(argv[1]);
        shin::context::call_hint_checks(argv[1]);
        shin::context::native_hint_checks(argv[1]);
        shin::context::direct_native_definitions(argv[1]);
        shin::context::operation_hint_checks(argv[1]);
        shin::context::scoped_operation_checks(argv[1]);
        shin::context::compound_operation_checks(argv[1]);
        shin::context::property_window_checks(argv[1]);
        shin::context::association_checks(argv[1]);
        shin::context::short_description_checks(argv[1]);
        shin::context::implementation_evidence_checks(argv[1]);
        shin::context::description_selection_checks(argv[1]);
        shin::context::glossary_location_checks(argv[1]);
        shin::context::repeated_partition_checks(argv[1]);
        shin::context::adjacent_declaration_checks(argv[1]);
        shin::context::handler_context_checks(argv[1]);
        shin::context::discovery_test::guard_checks(argv[1]);
        shin::context::guard_delivery_checks(argv[1]);
        shin::context::guard_effect_checks(argv[1]);
        shin::context::decision_scope_checks(argv[1]);
        shin::context::local_fact_range_checks(argv[1]);
        shin::context::incomplete_body_checks(argv[1]);
        shin::context::native_body_checks(argv[1]);
        shin::context::discovery_test::property_write_checks(argv[1]);
        shin::context::branch_owner_checks(argv[1]);
        shin::context::question_role_checks();
        shin::context::compound_field_window_checks();
        shin::context::discovery_test::action_checks(argv[1]);
        shin::context::complementary_field_checks(argv[1]);
        shin::context::operation_statement_checks(argv[1]);
        shin::context::contract_lookup_checks(argv[1]);
        shin::context::statement_search_checks(argv[1]);
        shin::context::implementation_detail_checks(argv[1]);
        shin::context::web_source_checks(argv[1]);
        if (argc == 2) shin::context::index_checks(argv[1]);
        std::cout << "source discovery: source binding, selection, limits and text passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
