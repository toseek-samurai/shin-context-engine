#pragma once

#include <sqlite3.h>
#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace shin::context {

// Query-local. A family of spellings is one vote, even if every spelling
// occurs in the same fragment. No project words are retained between queries.
class SourceConcepts {
    friend class SourceTerminology;
public:
    struct Word { std::string stem, spelling; };
    static constexpr std::size_t max_groups = 12;
    static constexpr int max_phrases = 48;
    static constexpr unsigned char subject_flag = 0x80;
    static constexpr std::size_t max_descriptions = 6;
    struct Support {
        std::uint32_t groups = 0, exact = 0;
        void include(unsigned char label);
        bool anchored() const;
    };
    // Sorted nonempty file ranges. Paths are borrowed from the immutable
    // source map or the selected routes for the lifetime of the search.
    struct File { sqlite3_int64 first; const std::string* path; };
    struct Candidate { sqlite3_int64 id; int nearby; };
    struct Ranking {
        std::array<int, max_groups> weights{};
        std::vector<Candidate> rows;
        std::vector<sqlite3_int64> descriptions;
        int score(Support support) const;
    };
    using Families = std::map<std::string, std::vector<Word>, std::less<>>;
    void prepare(const std::vector<Word>& words, const Families& vocabulary);
    std::size_t size() const { return group_count; }
    bool active() const { return !expression.empty(); }
    void count(std::string_view stem, Support& support) const;
    Ranking shortlist(sqlite3* db, const std::string& table, std::size_t limit,
                      std::span<const File> files = {}) const;
private:
    // A bit can only rule out a stem. The map owns the exact spelling
    // and the distinction between a direct match and a family member.
    std::array<std::uint32_t, 32> initials_by_length{};
    std::map<std::string, unsigned char, std::less<>> labels;
    std::vector<unsigned char> phrases;
    std::size_t group_count = 0;
    std::string expression;
};

fts5_api* source_fts_api(sqlite3* db);
void register_source_concepts(sqlite3* db);

// The chunk table is immutable for a reader. Dense publications use
// one-based IDs. Incremental ones supply their validated, sparse row order.
struct SourceTokenCounts {
    std::span<const std::int64_t> ids;
    std::span<std::uint16_t> lengths;
    double average = 0;
};
void bind_source_token_counts(sqlite3_stmt* statement, int parameter, SourceTokenCounts& counts);
}
