#pragma once

#include "context_types.h"
#include "execution_io.h"

namespace shin::context {

// Borrows immutable manifest rows. No file contents, permissions, or
// observations of the current worktree belong in this directory.
class ScannedSourceDirectory {
public:
    explicit ScannedSourceDirectory(const Json& manifest);
    const Json* find(std::string_view path) const;
    bool contains(std::string_view path) const { return find(path) != nullptr; }
private:
    std::vector<const Json*> rows_;
};

struct SourceReadRange {
    enum class Unit { line, byte };
    Unit unit;
    std::size_t begin, end;
};

SourceReadRange parse_source_read_range(const Json& value);
// The offsets must describe this exact content; parse the bounds first.
std::pair<std::size_t, std::size_t> resolve_source_range(
    const SourceReadRange& range, std::string_view content, const std::vector<std::size_t>& offsets);

// Share a directory handle inside one synchronous verification phase.
// The first read opens the root. Every call still reads and hashes the file.
class BoundSourceReader {
public:
    explicit BoundSourceReader(const fs::path& root) : root_(root) {}
    std::string read(const std::string& path, const std::string& expected_hash, std::size_t maximum_bytes);
private:
    fs::path root_;
    std::optional<SourceReadBatch> batch_;
};

std::string read_bound_source(const fs::path& root, const std::string& path,
                              const std::string& expected_hash, std::size_t maximum_bytes);
// Zero and the position after every LF, even a final LF. Range consumers
// that index the end of the last line also need a separate end sentinel.
enum class LineEnd { omit, append };
std::vector<std::size_t> source_line_offsets(std::string_view content, LineEnd end = LineEnd::omit);
// Borrows the caller's already verified buffer.
std::string_view source_physical_view(std::string_view content,
                                     const std::vector<std::size_t>& offsets, int start, int end);
std::string source_physical_range(const std::string& content,
                                  const std::vector<std::size_t>& offsets, int start, int end);

}  // namespace shin::context
