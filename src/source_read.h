#pragma once

#include "context_types.h"
#include "execution_io.h"

namespace shin::context {

struct SourceReadRange {
    enum class Unit { line, byte };
    Unit unit;
    std::size_t begin, end;
};

SourceReadRange parse_source_read_range(const Json& value);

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
std::vector<std::size_t> source_line_offsets(const std::string& content);
// Borrows the caller's already verified buffer.
std::string_view source_physical_view(std::string_view content,
                                     const std::vector<std::size_t>& offsets, int start, int end);
std::string source_physical_range(const std::string& content,
                                  const std::vector<std::size_t>& offsets, int start, int end);

}  // namespace shin::context
