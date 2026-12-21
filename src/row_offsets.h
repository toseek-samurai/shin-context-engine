#pragma once

#include "context_types.h"

namespace shin::context {

inline constexpr std::size_t kMaxGeneratedOffsetIndexLineBytes = 1024U * 1024U;
bool parse_row_offset_line(std::string_view line, RowOffset& out);

// A view of one immutable TSV owned by the enclosing GeneratedSnapshot.
// No cursor or selection is shared between queries.
class SparseRowOffsets {
public:
    static constexpr std::size_t minimum_bytes = 32U * 1024U;
    explicit SparseRowOffsets(std::string_view bytes) : bytes_(bytes) {}

    // nullopt keeps the ordinary bounded reader and its diagnostics.
    std::optional<std::vector<RowOffset>> select(const std::set<int>& ids) const;

private:
    static constexpr std::size_t stride = 64;
    static constexpr std::size_t max_blocks = 4096;
    std::vector<std::uint32_t> build() const;

    std::string_view bytes_;
    mutable std::once_flag once_;
    mutable std::vector<std::uint32_t> blocks_;
};

} // namespace shin::context
