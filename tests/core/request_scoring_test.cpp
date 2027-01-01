#include "context_internal.h"
#include "request_scoring.h"

#include <future>

using namespace shin::context;
namespace {
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
bool equal(const MatchScore& a, const MatchScore& b) {
    return a.total == b.total && a.components == b.components && a.matched_fields == b.matched_fields &&
        a.matched_groups == b.matched_groups && a.matched_group_indices == b.matched_group_indices;
}
void threshold_and_row_identity() {
    auto groups = prepare_term_groups({{"alpha"}, {"café"}, {"ручная проверка"}, {"absent"}});
    SectionRow section;
    section.path = "docs/guide.md"; section.heading = "Alpha";
    section.indexed_text = "café: ручная проверка"; section.level = 2;
    FactRow fact;
    fact.path = "src/policy.cpp"; fact.id = "stable"; fact.title = "Alpha";
    fact.summary = section.indexed_text; fact.source = "source-fact:cpp";
    RequestScoring work(groups);
    for (int threshold : {4, 3, 1, 0, -1, 2, 1}) {
        require(equal(score_section_match(section, groups, threshold),
                      score_section_match(section, groups, threshold, nullptr, &work)), "section threshold/provenance changed");
        require(equal(score_fact_match(fact, groups, threshold),
                      score_fact_match(fact, groups, threshold, nullptr, &work)), "fact threshold/provenance changed");
    }
    require(work.metrics()["score_computations"] == 2 && work.metrics()["score_reuses"] == 12,
            "thresholds did not share one complete row score");
    for (int changed = 0; changed < 5; ++changed) {
        auto value = fact;
        if (changed == 0) value.summary = "absent";
        if (changed == 1) value.authority_level = "history";
        if (changed == 2) value.status = "draft";
        if (changed == 3) value.evidence_kind = "test-source";
        if (changed == 4) value.start_line = 17;
        require(equal(score_fact_match(value, groups, 2), score_fact_match(value, groups, 2, nullptr, &work)),
                "same identifier hid changed row data");
    }
    require(work.metrics()["score_computations"] == 7, "row keys omitted source or provenance fields");
    // Prefix-only source evidence can become negative after its source penalty.
    auto prefixes = prepare_term_groups({{"alph"}, {"missing"}});
    prefixes[0][0].allow_prefix = true;
    fact = FactRow{}; fact.title = "AlphaSuffix"; fact.source = "source-fact:cpp";
    RequestScoring prefix_work(prefixes);
    for (int threshold : {2, 1, 2})
        require(equal(score_fact_match(fact, prefixes, threshold),
                      score_fact_match(fact, prefixes, threshold, nullptr, &prefix_work)), "prefix penalty or rejected score changed");
}
void aliases_and_prepared_fields() {
    auto groups = prepare_term_groups({{"alpha"}});
    SectionRow row; row.heading = "AlphaSuffix";
    RequestScoring work(groups);
    (void)score_section_match(row, groups, 1, nullptr, &work);
    auto changed = groups;
    changed[0][0].allow_prefix = true;
    require(equal(score_section_match(row, changed, 1), score_section_match(row, changed, 1, nullptr, &work)),
            "changed prefix policy reused a score");
    changed = prepare_term_groups({{"unrelated", "AlphaSuffix"}});
    require(equal(score_section_match(row, changed, 1), score_section_match(row, changed, 1, nullptr, &work)),
            "changed aliases reused a score");
    auto fields = section_match_fields(row);
    fields[1].score = 77;
    require(equal(score_section_match(row, groups, 1, &fields),
                  score_section_match(row, groups, 1, &fields, &work)), "caller-owned fields were ignored");
    require(work.metrics()["score_reuses"] == 0 && work.metrics()["uncacheable_calls"] == 3,
            "incompatible fields or groups were admitted");
}
void capacity_is_not_a_search_budget() {
    const auto groups = prepare_term_groups({{"alpha"}});
    for (std::size_t budget : {std::size_t{0}, std::size_t{16}, std::size_t{8192}, std::size_t{4U * 1024U * 1024U}}) {
        RequestScoring work(groups, budget, 2);
        for (int pass = 0; pass < 2; ++pass) for (int number = 0; number < 20; ++number) {
            SectionRow row; row.path = std::to_string(number); row.heading = "alpha";
            row.indexed_text.assign(10000, 'x');
            require(equal(score_section_match(row, groups, 1), score_section_match(row, groups, 1, nullptr, &work)),
                    "capacity exhaustion lost matching work");
        }
        const auto metrics = work.metrics();
        require(metrics["retained_entries"].get<std::size_t>() <= 2 &&
                metrics["retained_payload_bytes_estimate"].get<std::size_t>() <= budget,
                "request cache exceeded a retention bound");
        require(metrics["score_calls"] == 40, "capacity exhaustion skipped rows");
    }
    auto oversized = groups;
    oversized[0][0].phrase_keys.push_back(std::string(20000, 'x'));
    RequestScoring work(oversized, 8192);
    SectionRow row; row.heading = "alpha";
    require(equal(score_section_match(row, oversized, 1), score_section_match(row, oversized, 1, nullptr, &work)),
            "oversized key did not fall through");
    require(work.metrics()["retained_payload_bytes_estimate"] == 0 && work.metrics()["uncacheable_calls"] == 1,
            "group key allocation escaped the budget");
}
void projected_vocabulary_matches_complete_scoring() {
    const auto check = [](const PreparedTermGroups& groups, const std::string& text) {
        // Destroy the caller's original copy before the first use of the plan.
        RequestScoring work{PreparedTermGroups(groups)};
        SectionRow section;
        section.indexed_text = text;
        section.topics = {"cache", "controls"};
        FactRow fact;
        fact.summary = text;
        fact.identifier_terms = {"Cache-Control", "HTTPServer"};
        fact.path = "docs/reference.md";
        for (int threshold : {1, 2, 0}) {
            require(equal(score_section_match(section, groups, threshold),
                          score_section_match(section, groups, threshold, nullptr, &work)),
                    "projected section terms changed score or provenance");
            require(equal(score_fact_match(fact, groups, threshold),
                          score_fact_match(fact, groups, threshold, nullptr, &work)),
                    "projected fact terms changed score or provenance");
        }
    };
    const auto mixed = prepare_term_groups({{"missing", "strasse"}, {"cache-control", "cache"},
        {"HTTPServer", "server"}, {"alpha beta"}, {"alpha beta gamma"}, {"xy/zz"},
        {"café"}, {"проверка"}, {"C++"}, {"docs/reference.md"}});
    for (std::size_t padding : {0, 95, 96, 97, 4096}) {
        check(mixed, std::string(padding, ' ') +
              "Straße CACHE_control HTTPServer alpha beta gamma xy/zz cafe\u0301 проверка C++");
    }
    for (std::size_t size : {95, 96, 97, 128, 129}) {
        const std::string key(size, 'z');
        check(prepare_term_groups({{"missing"}, {key}}), "é " + key);
    }
    // A spelling can share the length and initial mask of an unrelated
    // spelling ('1' and 'q'). Only exact keys or complete phrases may score.
    const auto phrases = prepare_term_groups({{"query"}, {"1uery"}, {"beta gamma delta"},
        {"alpha beta"}, {"café beta gamma"}, {"cachecontrol"}, {"beta gamma delta extra"}});
    for (const std::string text : {"1uery alpha\t\n beta_gamma-delta cacheControl",
                                   "query cafe\u0301\u00a0beta     gamma deltaSuffix extra",
                                   "query alpha beta gap gamma delta extra /cacheControl/"}) {
        for (std::size_t length : {95U, 96U, 97U, 16384U, 16385U}) {
            check(phrases, std::string(length - text.size(), ' ') + text);
        }
    }
    // The high bit must survive. A 65th distinct key or a prefix forces
    // ordinary matching for the entire request, including earlier aliases.
    std::vector<std::string> aliases;
    for (int i = 0; i < 63; ++i) aliases.push_back("term" + std::to_string(i));
    aliases.push_back("zzlast");
    check(prepare_term_groups({aliases}), "é zzlast");
    aliases.push_back("zzoverflow");
    check(prepare_term_groups({aliases}), "é zzoverflow");
    auto prefix = prepare_term_groups({{"missing"}, {"head", "pref"}});
    prefix.back().back().allow_prefix = true;
    check(prefix, "é prefixOnly");

    const auto alternatives = prepare_term_groups({{"cache", "control"}, {"other", "server"},
        {"ffi", "office"}, {"kelvin"}, {"strasse"}, {"source-file"}, {"query"}, {"alpha beta"}});
    // An ASCII plan still has to match Unicode fields. A Unicode alias in
    // an otherwise ASCII plan also needs the ordinary folding checks.
    check(prepare_term_groups({{"alpha", "café"}, {"kelvin"}}), "cafe\u0301 Kelvin");
    check(prepare_term_groups({{"strasse"}, {"office"}, {"kelvin"}}), "Straße oﬃce Kelvin");
    for (const std::string text : {"Control HTTPServer", "oﬃce Kelvin Straße", "sourceFile alpha-beta",
             "query", "1uery", "alpha.bEta", "cache CONTROL", "source/file"}) {
        for (std::size_t length : {0, 95, 96, 97}) {
            check(alternatives, text + std::string(length > text.size() ? length - text.size() : 0, ' '));
        }
    }
    // Many groups may share a small number of keys. No group beyond the
    // byte-filter capacity may be discarded or use another group's mask.
    std::vector<std::vector<std::string>> repeated(64, {"absent"});
    repeated.push_back({"present"});
    check(prepare_term_groups(repeated), "PRESENT");

    // A late field or alias can provide the only primary match. Pruning
    // other fields must preserve its score, topic booster and group number.
    FactRow row;
    row.identifier_terms.assign(255, "unrelated");
    row.identifier_terms.push_back("CacheControl");
    row.topics = {"unrelated", "cache"};
    for (std::size_t count : {1U, 64U, 65U}) {
        std::vector<std::vector<std::string>> groups(count, {"missing"});
        groups.back() = {"absent", "cache"};
        const auto prepared = prepare_term_groups(groups);
        RequestScoring work(prepared);
        const auto score = score_fact_match(row, prepared, 1, nullptr, &work);
        require(score.total > 0 && score.matched_group_indices == std::vector<int>{static_cast<int>(count - 1)} &&
                score.components.contains("topics") && equal(score, score_fact_match(row, prepared, 1)),
                "early field rejection discarded a late match or topic booster");
    }
}
void normalized_pairs_and_compounds() {
    const auto terms = lexical_match_terms("alpha\t\n\tBETA---Gamma cafe\u0301\u00a0delta HTTPServerCache");
    for (const std::string key : {"alpha beta", "beta gamma", "gamma café", "café delta",
                                  "http server", "server cache", "httpserver", "servercache"}) {
        require(std::binary_search(terms.begin(), terms.end(), key), "adjacent word or identifier key missing");
    }
    const auto groups = prepare_term_groups({{"alpha beta gamma"}, {"alpha gamma beta"}, {"1uery"}});
    RequestScoring work(groups);
    SectionRow row;
    row.indexed_text = "query alpha---beta\t gamma";
    const auto match = score_section_match(row, groups, 1, nullptr, &work);
    require(match.matched_group_indices == std::vector<int>{0}, "phrase order or spelling collision affected scoring");
}
// Keep changing row identity so the full-row cache cannot hide field misses.
MatchScore check_fact(RequestScoring& work, const PreparedTermGroups& groups, FactRow& row, int required = 1) {
    ++row.line;
    const auto score = score_fact_match(row, groups, required, nullptr, &work);
    require(equal(score, score_fact_match(row, groups, required)), "field reuse changed score or provenance");
    return score;
}

void coverage_reuses_without_retaining_rows() {
    const auto groups = prepare_term_groups({{"cobalt"}, {"harbor"}});
    RequestScoring work(groups);
    FactRow row;
    row.id = "shared"; row.path = "src/cobalt.cpp";
    const auto expected = score_fact_match(row, groups, 1);
    require(expected.total > 0 && work.fact(row, groups, 2, nullptr).total == 0,
            "fixture needs a partial match");
    require(equal(work.coverage_fact(row, groups), expected) && work.metrics()["score_reuses"] == 1,
            "coverage did not recover the earlier complete score");
    for (int i = 0; i < 1200; ++i) {
        row.line = i + 2;
        row.title = i % 2 ? "harbor" : "quartz";
        require(equal(work.coverage_fact(row, groups), score_fact_match(row, groups, 1)),
                "coverage confused facts sharing the same identifier");
    }
    const auto info = work.metrics();
    require(info["retained_entries"] == 1 && info["score_reuses"] == 1 && info["field_score_reuses"] > 0,
            "coverage should reuse fields without displacing earlier rows");
    const auto other = prepare_term_groups({{"quartz"}});
    require(equal(work.coverage_fact(row, other), score_fact_match(row, other, 1)),
            "coverage reused a different query");
    require(equal(work.fact(row, groups, 2, nullptr), score_fact_match(row, groups, 2)) &&
            work.metrics()["retained_entries"] == 2, "coverage disabled later retention");
}

void field_identity_and_capacity() {
    const auto groups = prepare_term_groups({{"alpha"}, {"unrelated"}});
    RequestScoring work(groups);
    FactRow row;
    row.path = "alpha";
    const auto first = check_fact(work, groups, row);
    require(work.metrics()["field_score_probes"] == 0, "one row should not allocate field storage");
    check_fact(work, groups, row, 2);
    const auto repeated = check_fact(work, groups, row);
    require(equal(first, repeated) && work.metrics()["field_score_reuses"] > 0, "no cross-row path reuse");
    SectionRow section;
    section.path = row.path;
    require(equal(score_section_match(section, groups, 1),
                  score_section_match(section, groups, 1, nullptr, &work)), "section reused the fact path weight");
    row.path.clear();
    row.record_type = "alpha";
    const auto type = check_fact(work, groups, row);
    row.record_type.clear();
    row.identifier_terms = {"alpha"};
    const auto identifier = check_fact(work, groups, row);
    require(type.total != first.total && identifier.total != type.total, "field roles need different scores");

    // Select a real collision for this standard library rather than hard-coding a hash.
    const auto slot = [](std::string_view text) { return std::hash<std::string_view>{}(text) % FieldScoreCache::slots; };
    std::string miss;
    for (int i = 0; i < 10000 && miss.empty(); ++i) {
        const auto name = "xalphax" + std::to_string(i);
        if (slot(name) == slot("alpha")) miss = name;
    }
    require(!miss.empty(), "could not build collision fixture");
    row.identifier_terms.clear();
    for (const auto& text : std::vector<std::string>{"alpha", miss, miss, "alpha", "alpha"}) {
        row.path = text;
        require((check_fact(work, groups, row).total > 0) == (text == "alpha"),
                "colliding positive or negative score escaped its key");
    }
    require(work.metrics()["score_reuses"] == 0, "test unexpectedly reused a complete row");
    for (auto bytes : {0U, 8192U, 32768U}) {
        RequestScoring small(groups, bytes, 1);
        for (int i = 0; i < 16; ++i) check_fact(small, groups, row);
        const auto info = small.metrics();
        require(info["retained_payload_bytes_estimate"].get<std::size_t>() <= bytes &&
                info["retained_entries"].get<std::size_t>() <= 1, "field storage escaped request budget");
        require((info["field_score_reuses"] > 0) == (bytes == 32768), "wrong field cache budget fallback");
    }
}

void field_boundaries_and_replay() {
    const auto exercise = [](const PreparedTermGroups& groups, std::string path, bool cacheable) {
        RequestScoring work{PreparedTermGroups(groups)};
        FactRow row;
        row.path = std::move(path);
        for (int required : {1, 2, 1, 0}) check_fact(work, groups, row, required);
        const auto info = work.metrics();
        require((info["field_score_reuses"] > 0) == cacheable, "unexpected field reuse at boundary");
    };
    const auto word = prepare_term_groups({{"alpha"}});
    for (std::size_t n : {95, 96, 97, 4096}) {
        exercise(word, "alpha/" + std::string(n - 6, 'x'), n <= 96);
        const std::string start = "alpha/é";
        exercise(word, start + std::string(n - start.size(), 'z'), n <= 96);
    }
    const auto mixed = prepare_term_groups({{"absent", "strasse"}, {"café"}, {"alpha beta gamma"},
        {"gamma alpha beta"}, {"ПРОВЕРКА"}, {"HTTPServer"}, {"cache-control"}});
    exercise(mixed, "Straße/cafe\u0301/alpha---beta gamma/проверка/HTTPServer/CacheControl", true);
    exercise(prepare_term_groups({{"alpha"}, {"beta"}}), std::string("alpha\0beta", 10), true);
    auto prefixed = word;
    prefixed[0][0].allow_prefix = true;
    exercise(prefixed, "alphasuffix", false);
    for (std::size_t n : {64, 65}) {
        std::vector<std::vector<std::string>> repeated(n, {"absent"});
        repeated.back() = {"alpha"};
        exercise(prepare_term_groups(repeated), "alpha", n == 64);
    }
    // Unicode forces vocabulary preparation on the first group. The last
    // group must still see the highest bit of the restored 64-key vocabulary.
    std::vector<std::vector<std::string>> full{{"café"}};
    for (int i = 0; i < 62; ++i) full.push_back({"item" + std::to_string(i)});
    full.push_back({"zulu"});
    exercise(prepare_term_groups(full), "cafe\u0301/zulu", true);
    full.back().push_back("extra");
    exercise(prepare_term_groups(full), "cafe\u0301/zulu", false);
}

void shared_spelling_and_early_rejection() {
    const auto check = [](const std::vector<std::string>& spellings, const std::string& text, bool hit) {
        const auto groups = prepare_term_groups({spellings});
        RequestScoring work(groups);
        FactRow fact;
        fact.path = text;
        SectionRow section;
        section.indexed_text = text;
        section.topics = {"client"}; // a topic cannot win without primary evidence
        for (int i = 0; i < 3; ++i) {
            require((check_fact(work, groups, fact).total > 0) == hit, "wrong shared spelling result");
            section.level = i + 1;
            const auto score = score_section_match(section, groups, 1, nullptr, &work);
            require(equal(score, score_section_match(section, groups, 1)) && (score.total > 0) == hit,
                    "early rejection changed section or topic evidence");
        }
    };
    // A compact hit alone does not establish a word boundary or a phrase.
    check({"client", "clients"}, "tneilc", false);
    check({"client", "clients"}, "clientele", false);
    check({"client", "clients"}, "CLIENTS", true);
    check({"clients", "client"}, "client", true);
    check({"client", "api-client"}, "apiClient", true);
    check({"alpha beta gamma", "alpha beta gammas"}, "alpha betagamma", false);
    check({"alpha beta gamma", "alpha beta gammas"}, "alpha-beta gamma", true);
    // Non-overlapping aliases, Unicode, and lengths outside the substring
    // probe must still reach their ordinary comparisons.
    check({"policy", "policies"}, "policies", true);
    check({"client", "customer"}, "customer", true);
    check({"office", "offices"}, "oﬃce", true);
    check({"café", "cafés"}, "cafe\u0301s", true);
    for (std::size_t size : {31, 32, 33, 96, 127}) {
        const std::string key(size, 'x');
        check({key, key + "s"}, key + "s", true);
        check({"x", key}, "unrelated", false);
        check({"client", key + "client"}, "client", true);
    }
    for (const auto size : {kMaxSectionIndexedTextBytes, kMaxSectionIndexedTextBytes + 1}) {
        check({"clients", "client"}, std::string(size - 6, ' ') + "client", true);
    }
}

void spelling_windows_and_word_boundaries() {
    using Kind = LexicalMatchKind;
    const auto check = [](const std::string& text, const std::string& key, Kind expected, bool prefix = false) {
        auto term = prepare_match_term(key);
        term.allow_prefix = prefix;
        FieldMatchInput field{"summary", text, 20, true};
        require(field_match_kind(field, term) == expected, "wrong spelling or word boundary");
    };
    // Each offset is measured in folded bytes. Cover every lane, the
    // scalar tail, and a candidate that straddles two blocks.
    for (std::size_t width : {2, 3, 15, 16, 17, 31, 32, 33, 63, 96, 127, 128}) {
        const auto key = "a" + std::string(width - 2, 'b') + "z";
        for (std::size_t offset = 0; offset <= 48; ++offset) {
            const auto before = std::string(offset, 'x') + " / ";
            check(before + key, key, Kind::exact);
            check(before + key + " " + std::string(48 - offset, 'x'), key, Kind::exact);
            check(before + key.substr(0, width - 1), key, Kind::none);
            if (width > 32) {
                check(before + "c" + key.substr(1), key, Kind::none);
                check(before + key.substr(1) + " " + key, key, Kind::exact);
            }
        }
    }
    // A matching first and last byte can precede the real hit.
    check("cxxxe " + std::string(40, 'x') + " CACHE", "cache", Kind::exact);
    check("cxxxe " + std::string(40, 'x') + " cxxxe", "cache", Kind::none);
    // Prove the long-key filter against a complete vocabulary that never
    // visits the spelling probe. Exercise both orders on one reused field.
    for (std::size_t width : {32, 33, 64, 96, 127, 128}) {
        const auto key = "k" + std::string(width - 2, 'a') + "z";
        const auto suffix_match = "b" + key.substr(1);
        const auto folded = "K" + key.substr(1);
        for (const auto& text : {key, folded, suffix_match, suffix_match + " " + key,
                                 std::string(100, 'x') + " " + key, key + "extra"}) {
            for (const bool reversed : {false, true}) {
                FieldMatchInput actual{"summary", text, 20, true};
                FieldMatchInput reference{"summary", text, 20, true};
                reference.lexical_terms = lexical_match_terms(text);
                reference.lexical_ready = true;
                for (const bool first : {reversed, !reversed}) {
                    const auto term = prepare_match_term(first ? key : suffix_match);
                    require(field_match_kind(actual, term) == field_match_kind(reference, term),
                            "long spelling changed complete vocabulary evidence");
                }
            }
        }
    }
    // Repeated pairs can pass the cheap test throughout the first block.
    // Put the only true spelling at each start of the next block or tail.
    for (std::size_t start = 16; start <= 48; ++start) {
        std::string periodic;
        while (periodic.size() < start) periodic += "ab";
        periodic.resize(start);
        check(periodic + " ACDB", "acdb", Kind::exact);
        check(periodic + " ACDB " + std::string(64, 'x'), "acdb", Kind::exact);
        check(periodic + " ACDBsuffix", "acdb", Kind::none);
        check(periodic + " acdbSuffix", "acdb", Kind::exact);
        check(periodic + " acdbable", "acdb", Kind::prefix, true);
    }
    for (const std::string key : {"aa", "aaaa", "aba", "abaaaa", "abcba"}) {
        const std::string run(96, 'a');
        check(run + " " + key, key, Kind::exact);
        check(run + "x" + key, key, Kind::none);
    }
    check("HTTPServerCache", "server", Kind::exact);
    check("gzip2Cache", "cache", Kind::exact);
    check("precachecache", "cache", Kind::none);
    check("cacheable", "cache", Kind::prefix, true);
    check(std::string("cache\0client", 12), "client", Kind::exact);
    check("Straße", "strasse", Kind::exact);
    for (auto length : {kMaxSectionIndexedTextBytes - 1, kMaxSectionIndexedTextBytes,
                        kMaxSectionIndexedTextBytes + 1}) {
        for (char initial : {'a', 'A'}) {
            auto text = std::string(length - 6, initial) + " alpha";
            check(text, "alpha", Kind::exact);
            text.back() = 'z';
            check(text, "alpha", Kind::none);
        }
        check(std::string(length - 8, 'x') + " al-pha ", "alpha", Kind::exact);
        check(std::string(length - 8, 'x') + " al pha ", "alpha", Kind::none);
        check(std::string(length - 8, 'x') + " ALPHA  ", "alpha", Kind::exact);
        check(std::string(length - 9, 'x') + " Straße ", "strasse", Kind::exact);
    }
}

void changed_groups_and_caller_fields() {
    const auto groups = prepare_term_groups({{"alpha"}, {"beta"}});
    RequestScoring work(groups);
    FactRow row;
    row.path = "alpha";
    for (int i = 0; i < 3; ++i) check_fact(work, groups, row);
    const auto before = work.metrics();
    const auto reversed = prepare_term_groups({{"beta"}, {"alpha"}});
    check_fact(work, reversed, row);
    check_fact(work, prepare_term_groups({{"missing"}, {"beta", "alpha"}}), row);
    auto prepared = fact_match_fields(row);
    for (auto& field : prepared) if (field.name == "path") field.score = 72;
    auto other = prepared;
    require(equal(score_fact_match(row, groups, 1, &prepared, &work),
                  score_fact_match(row, groups, 1, &other)), "prepared field lost its own weight");
    require(work.metrics()["field_score_probes"] == before["field_score_probes"],
            "foreign groups or prepared fields touched the field table");
    check_fact(work, groups, row);
    require(work.metrics()["field_score_reuses"] > before["field_score_reuses"], "foreign groups polluted the cache");
}

void independent_requests() {
    std::vector<std::future<void>> tasks;
    for (int worker = 0; worker < 8; ++worker) tasks.push_back(std::async(std::launch::async, [worker] {
        const auto groups = prepare_term_groups({{"alpha"}, {"beta"}});
        SectionRow row; row.heading = "alpha beta";
        for (int request = 0; request < 4; ++request) {
            RequestScoring work(groups);
            for (int threshold : {2, 1, 0})
                require(equal(score_section_match(row, groups, threshold),
                              score_section_match(row, groups, threshold, nullptr, &work)), "concurrent request changed scoring");
            require(work.metrics()["score_computations"] == 1 && work.metrics()["score_reuses"] == 2,
                    "scoring state leaked across requests");
            const auto terms = prepare_term_groups({{(worker + request) % 2 ? "alpha" : "alpah"}});
            RequestScoring independent(terms);
            FactRow fact;
            fact.path = "alpha";
            for (int i = 0; i < 2; ++i) check_fact(independent, terms, fact);
            require(independent.metrics()["field_score_reuses"] == 0, "field result survived another request");
            check_fact(independent, terms, fact);
            require(independent.metrics()["field_score_reuses"] == 1, "request-local field reuse missing");
        }
    }));
    for (auto& task : tasks) task.get();
}
}
int main() {
    try {
        threshold_and_row_identity(); aliases_and_prepared_fields();
        capacity_is_not_a_search_budget(); projected_vocabulary_matches_complete_scoring();
        normalized_pairs_and_compounds(); field_identity_and_capacity(); field_boundaries_and_replay();
        shared_spelling_and_early_rejection(); changed_groups_and_caller_fields(); independent_requests();
        coverage_reuses_without_retaining_rows();
        spelling_windows_and_word_boundaries();
        std::cout << "request scoring: 12 groups passed\n";
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
