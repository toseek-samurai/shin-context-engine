#include "source_concepts.h"
#include "context_internal.h"
#include "source_routing.h"
#include "source_query_terms.h"
#include <bit>
#include <cmath>
#include <queue>
#include <tuple>

namespace shin::context {
namespace {
constexpr unsigned char direct = 0x80;
constexpr int max_phrases = SourceConcepts::max_phrases;

void checked(bool ok) {
    if (!ok) throw CliError("source-discovery-sql", "source-discovery", "Could not rank the source vocabulary.",
                            1, false, "Retry the source query.");
}

// FTS supplies one posting list for each quoted alternative in the query.
// Only presence matters. Do not fetch, tokenize or copy whole source rows
// while ranking potentially thousands of matches.
void coverage(const Fts5ExtensionApi* api, Fts5Context* fts, sqlite3_context* result,
              int argc, sqlite3_value** args) noexcept {
    const int count = api->xPhraseCount(fts);
    if (argc != 1 || count <= 0 || count > max_phrases || sqlite3_value_bytes(args[0]) != count) {
        sqlite3_result_error_code(result, SQLITE_MISMATCH);
        return;
    }
    const auto* groups = static_cast<const unsigned char*>(sqlite3_value_blob(args[0]));
    if (!groups) { sqlite3_result_error_nomem(result); return; }
    SourceConcepts::Support support;
    for (int i = 0; i < count; ++i) {
        Fts5PhraseIter it{};
        int column = -1;
        const auto rc = api->xPhraseFirstColumn(fts, i, &it, &column);
        if (rc != SQLITE_OK) { sqlite3_result_error_code(result, rc); return; }
        if (column == 0) support.include(groups[i]);
    }
    sqlite3_result_int64(result, (sqlite3_int64{support.exact} << 32) | support.groups);
}

// Count distinct pairings between two query fields in the index's own
// token order. Do not materialize the text or let repetitions multiply a
// vote. The ranking is provisional until the original source is checked.
void pair_count(const Fts5ExtensionApi* api, Fts5Context* fts, sqlite3_context* result,
                int argc, sqlite3_value** args) noexcept {
    const int phrases = api->xPhraseCount(fts);
    if (argc != 1 || phrases <= 0 || phrases > max_phrases || sqlite3_value_bytes(args[0]) != phrases) {
        sqlite3_result_error_code(result, SQLITE_MISMATCH);
        return;
    }
    const auto* labels = static_cast<const unsigned char*>(sqlite3_value_blob(args[0]));
    if (!labels) { sqlite3_result_error_nomem(result); return; }
    int count = 0;
    const auto rc = api->xInstCount(fts, &count);
    if (rc != SQLITE_OK) { sqlite3_result_error_code(result, rc); return; }
    std::array<unsigned, SourceConcepts::max_groups> edges{};
    int last = -2, previous = 0;
    int pairs = 0;
    for (int i = 0; i < std::min(128, count); ++i) {
        int phrase, column, at;
        const auto read = api->xInst(fts, i, &phrase, &column, &at);
        if (read != SQLITE_OK) { sqlite3_result_error_code(result, read); return; }
        if (column || phrase < 0 || phrase >= phrases) continue;
        const int label = labels[phrase];
        if (at > 0 && at - 1 == last && ((label ^ previous) & SourceConcepts::subject_flag)) {
            const auto a = static_cast<unsigned>(std::min(label, previous));
            const auto b = static_cast<unsigned>(std::max(label, previous) ^ SourceConcepts::subject_flag);
            if (a < edges.size() && b < edges.size() && !(edges[a] & (1U << b))) {
                ++pairs;
                edges[a] |= 1U << b;
            }
        }
        last = at;
        previous = label;
    }
    sqlite3_result_int(result, pairs);
}
}

fts5_api* source_fts_api(sqlite3* db) {
    sqlite3_stmt* raw = nullptr;
    const auto rc = sqlite3_prepare_v2(db, "SELECT fts5(?)", -1, &raw, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    fts5_api* api = nullptr;
    checked(rc == SQLITE_OK && sqlite3_bind_pointer(raw, 1, &api, "fts5_api_ptr", nullptr) == SQLITE_OK &&
            sqlite3_step(raw) == SQLITE_ROW && api && api->iVersion >= 3);
    return api;
}

void register_source_concepts(sqlite3* db) {
    auto* api = source_fts_api(db);
    checked(api->xCreateFunction(api, "shin_coverage", nullptr, coverage, nullptr) == SQLITE_OK);
    checked(api->xCreateFunction(api, "shin_pairs", nullptr, pair_count, nullptr) == SQLITE_OK);
}

void SourceConcepts::Support::include(unsigned char label) {
    const auto bit = std::uint32_t{1} << (label & 31U);
    groups |= bit;
    if (label & direct) exact |= bit;
}

bool SourceConcepts::Support::anchored() const {
    return exact && std::popcount(groups) >= 2;
}

int SourceConcepts::Ranking::score(Support support) const {
    int total = 0;
    for (auto bits = support.groups; bits; bits &= bits - 1) {
        const auto index = std::countr_zero(bits);
        total += weights[index] * ((support.exact >> index) & 1 ? 4 : 3);
    }
    return total;
}

void SourceConcepts::prepare(const std::vector<Word>& words, const Families& vocabulary) {
    // Very long descriptions and non-English tokens retain the original
    // lexical plan. Never truncate a question to make a second plan fit.
    if (words.size() < 3 || words.size() > max_groups) return;
    std::map<std::string, std::string> spellings;
    std::size_t groups = 0;
    for (const auto& word : words) {
        if (word.spelling.size() > 48 || word.spelling.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") != word.spelling.npos) return;
        if (!labels.contains(word.stem)) {
            const auto family = vocabulary.find(word.stem);
            const auto group = static_cast<unsigned char>(groups++);
            if (family != vocabulary.end()) for (const auto& alias : family->second) {
                labels.emplace(alias.stem, group);
                spellings.emplace(alias.stem, alias.spelling);
            }
            labels.emplace(word.stem, group);
        }
        labels.at(word.stem) |= direct;
        spellings[word.stem] = word.spelling;
    }
    if (groups < 3 || labels.size() > max_phrases) return;
    group_count = groups;
    for (const auto& [stem, label] : labels) {
        if (!expression.empty()) expression += " OR ";
        expression += '"' + spellings.at(stem) + '"';
        phrases.push_back(label);
    }
}

void SourceConcepts::count(std::string_view stem, Support& support) const {
    if (const auto found = labels.find(stem); found != labels.end()) support.include(found->second);
}

SourceConcepts::Ranking SourceConcepts::shortlist(sqlite3* db, const std::string& table, std::size_t limit,
                                                  std::span<const File> files) const {
    if (!active() || !limit) return {};
    const auto sql = "SELECT rowid,shin_coverage(" + table + ",?1) FROM " + table +
                     " WHERE " + table + " MATCH ?2 ORDER BY rowid";
    sqlite3_stmt* raw = nullptr;
    const auto rc = sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
    checked(rc == SQLITE_OK && sqlite3_bind_blob(raw, 1, phrases.data(), static_cast<int>(phrases.size()), SQLITE_STATIC) == SQLITE_OK &&
            sqlite3_bind_text(raw, 2, expression.c_str(), -1, SQLITE_STATIC) == SQLITE_OK);
    // Compute inverse frequency for the union of a family's postings. A
    // frequent alias must not inherit the weight of a rare query spelling.
    struct Row { sqlite3_int64 id; Support support; };
    std::vector<Row> matches;
    std::array<std::size_t, max_groups> counts{};
    for (;;) {
        const auto step = sqlite3_step(raw);
        if (step == SQLITE_DONE) break;
        if (step == SQLITE_INTERRUPT)
            throw CliError("source-discovery-timeout", "source-discovery", "Term selection exceeded the source search time limit.",
                           1, false, "Check system load and retry the query.");
        checked(step == SQLITE_ROW && matches.size() < kSourceIndexRows);
        const auto bits = sqlite3_column_int64(raw, 1);
        Support support{static_cast<std::uint32_t>(bits), static_cast<std::uint32_t>(bits >> 32)};
        for (auto mask = support.groups; mask; mask &= mask - 1) ++counts[std::countr_zero(mask)];
        matches.push_back({sqlite3_column_int64(raw, 0), support});
    }
    Ranking ranking;
    // Smooth rarity so one unusual word cannot monopolize a long query.
    for (std::size_t i = 0; i < max_groups; ++i)
        ranking.weights[i] = 100 + static_cast<int>(25 * std::log((matches.size() + 1.) / (counts[i] + 1.)));
    // File routing already has one vocabulary per file. In a partitioned
    // source index use neighboring postings for recall only, without reading
    // any extra source bytes or joining unrelated files.
    using Entry = std::tuple<int, sqlite3_int64, int>;
    std::priority_queue<Entry> best;
    // Routed rows do not carry file roles. Rank their metadata before
    // spending a description slot on a real test or guide. The text
    // inspection limit stays the same in both layouts.
    const auto description_locators = files.empty() ? limit : max_descriptions;
    std::priority_queue<std::pair<int, sqlite3_int64>> prose;
    const std::string* last_path = nullptr;
    bool skip = false;
    for (std::size_t i = 0; i < matches.size(); ++i) {
        const auto& [id, evidence] = matches[i];
        if (!evidence.anchored()) continue;
        auto region = evidence;
        const auto consider_description = [&] {
            if (std::popcount(evidence.exact) < 2 || std::popcount(evidence.groups) < 3) return;
            prose.emplace(-ranking.score(evidence), id);
            if (prose.size() > description_locators) prose.pop();
        };
        if (files.empty()) {
            // File vocabulary rows are locators. The caller checks the path
            // role before spending a verification slot on a description.
            consider_description();
        } else {
            while (files.size() > 1 && files[1].first <= id) files = files.subspan(1);
            const auto& file = files.front();
            checked(id >= file.first);
            if (file.path != last_path) {
                skip = !source_implementation_candidate(*file.path);
                last_path = file.path;
            }
            if (skip) {
                // Reuse the same posting lists. A test title or guide covering
                // independent concepts can outrank repeated single-term prose.
                consider_description();
                continue;
            }
            constexpr std::size_t radius = 2;
            for (auto n = i > radius ? i - radius : 0; n < matches.size() && n <= i + radius; ++n) {
                const auto& neighbor = matches[n];
                if (neighbor.id < file.first || (files.size() > 1 && neighbor.id >= files[1].first) ||
                    std::abs(neighbor.id - id) > static_cast<sqlite3_int64>(radius)) continue;
                region.groups |= neighbor.support.groups;
                region.exact |= neighbor.support.exact;
            }
        }
        const auto nearby = ranking.score(region);
        const Entry next{-ranking.score(evidence) - nearby, id, nearby};
        if (best.size() == limit) {
            if (next >= best.top()) continue;
            best.pop();
        }
        best.push(next);
    }
    while (!best.empty()) {
        const auto& [score, id, nearby] = best.top();
        ranking.rows.push_back({id, nearby});
        best.pop();
    }
    while (!prose.empty()) {
        ranking.descriptions.push_back(prose.top().second);
        prose.pop();
    }
    std::reverse(ranking.descriptions.begin(), ranking.descriptions.end());
    std::reverse(ranking.rows.begin(), ranking.rows.end());
    return ranking;
}
}
