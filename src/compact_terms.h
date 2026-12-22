#pragma once

#include "context_types.h"
#include <absl/container/inlined_vector.h>
#include <memory_resource>
#include <span>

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
// A term with one or two hits needs no separate row allocation.
using GeneratedPostings = absl::InlinedVector<GeneratedPostingRow, 2>;
using GeneratedPostingMap = std::unordered_map<std::string, GeneratedPostings>;
// A run owns complete rows in wire order. Only the active part of a
// worker's range needs a hash table. Finished runs pack keys and lists
// contiguously, without pointers into the worker's scratch storage.
class PostingRun {
public:
    explicit PostingRun(const GeneratedPostingMap& postings);
    std::size_t size() const { return compact_.empty() ? ends_.size() : compact_.size(); }
    std::string_view key(std::size_t i) const;
    // A narrow list borrows the caller's scratch until the next lookup.
    std::span<const GeneratedPostingRow> rows(std::size_t i, std::vector<GeneratedPostingRow>& scratch) const;
private:
    struct End { std::size_t key, row; };
    struct CompactEnd { std::uint32_t key, row; };
    End end(std::size_t i) const;
    PostingKind kind_{};
    int base_ = 0;
    std::pmr::vector<CompactEnd> compact_;
    std::pmr::vector<std::uint16_t> offsets_;
    std::pmr::vector<End> ends_;
    std::pmr::string keys_;
    std::pmr::vector<GeneratedPostingRow> rows_;
};
using PostingBatches = std::vector<PostingRun>;
struct MergedTerms {
    std::string bytes;
    std::size_t count = 0, copied = 0, remapped = 0;
};
MergedTerms encode_generated_terms(PostingBatches&& batches, const TermRowCounts& counts,
                                   BuildPhaseTimings* timings = nullptr);
// The delta contains all non-fact rows and only new or changed fact rows.
// A negative destination drops the corresponding old row.
MergedTerms merge_generated_terms(std::string_view previous, const std::vector<int>& old_to_new,
                                  const PostingBatches& delta, const TermRowCounts& counts,
                                  BuildPhaseTimings* timings = nullptr);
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
