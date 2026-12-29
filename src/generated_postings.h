#pragma once

#include "compact_terms.h"
#include <absl/container/inlined_vector.h>
#include <memory_resource>
#include <span>

namespace shin::context {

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
    // Raw keys and one byte per posting give the encoder a cheap sizing
    // hint. Neither repeated keys nor delta widths are known until merge.
    std::size_t encoded_size_hint() const { return keys_.size() + offsets_.size() + rows_.size(); }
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
    std::size_t retained_records = 0, retained_bytes = 0;
};
MergedTerms encode_generated_terms(PostingBatches&& batches, const TermRowCounts& counts,
                                   BuildPhaseTimings* timings = nullptr);
// The delta contains all non-fact rows and only new or changed fact rows.
// A negative destination drops the corresponding old row.
MergedTerms merge_generated_terms(std::string_view previous, const std::vector<int>& old_to_new,
                                  const PostingBatches& delta, const TermRowCounts& counts,
                                  BuildPhaseTimings* timings = nullptr);

} // namespace shin::context
