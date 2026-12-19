#pragma once

#include "context_types.h"

namespace shin::context {

inline constexpr std::string_view kTermIndexFormat = "shin.lexical.v2";

using TermRowCounts = std::array<std::uint32_t, 5>;
// Portable little-endian v2. Each group of 16 terms starts with an independent
// key. Subsequent keys share byte prefixes. Only nonempty row lists are stored.
std::string encode_compact_terms(const TermPostingMap& postings, const TermRowCounts& counts);

// During generation, keep one vector per term with row kinds in wire order.
enum class PostingKind : unsigned char { section, fact, decision, contract, runbook };
struct GeneratedPostingRow {
    int index;
    PostingKind kind;
};
using GeneratedPostingMap = std::unordered_map<std::string, std::vector<GeneratedPostingRow>>;
std::string encode_generated_terms(GeneratedPostingMap&& postings, const TermRowCounts& counts);
struct MergedTerms {
    std::string bytes;
    std::size_t count = 0, copied = 0, remapped = 0;
};
// The delta contains all non-fact rows and only new or changed fact rows.
// A negative destination drops the corresponding old row.
MergedTerms merge_generated_terms(std::string_view previous, const std::vector<int>& old_to_new,
                                  const GeneratedPostingMap& delta, const TermRowCounts& counts);
TermRowCounts term_row_counts(const Json& manifest);
std::uint32_t compact_term_count(const Json& manifest);

class CompactTerms {
public:
    CompactTerms(std::istream& input, const TermRowCounts& expected);
    std::uint32_t size() const { return count_; }
    std::string term(std::uint32_t id);
    TermPosting posting(std::uint32_t id);
    std::uint32_t lower_bound(std::string_view key);
    void validate_all();
private:
    std::istream& input_;
    TermRowCounts counts_;
    std::uint32_t count_ = 0;
    std::uint64_t bytes_ = 0;
    std::uint64_t data_start_ = 0;
    std::pair<std::uint64_t, std::uint64_t> block_range(std::uint32_t block);
    // One request-scoped stream cursor. Only the current and next ordinal
    // may use its window. A full validation always starts with a fresh read.
    struct Cursor {
        std::optional<std::uint32_t> id;
        std::string key;
        std::array<char, 1024> buffer;
        std::uint64_t base = 0, limit = 0, payload = 0;
        std::size_t available = 0;
        std::uint32_t length = 0;
    } cursor_;
    void seek(std::uint32_t id);
    void read_into(std::uint64_t offset, char* data, std::size_t bytes);
    std::string read(std::uint64_t offset, std::size_t bytes);
};

} // namespace shin::context
