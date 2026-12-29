#pragma once

#include "context_types.h"

namespace shin::context {

// One synchronous scan owns the root. Concurrent reads borrow it until
// their workers join. No file descriptor or body survives the batch.
class SourceReadBatch {
public:
    enum class Purpose { observation, execution };
    explicit SourceReadBatch(const fs::path& root, Purpose purpose = Purpose::observation);
    ~SourceReadBatch();
    SourceReadBatch(const SourceReadBatch&) = delete;
    SourceReadBatch& operator=(const SourceReadBatch&) = delete;
    std::string read(const std::string& relative_path, std::size_t maximum_bytes) const;
    // The stamp belongs to these bytes only. An optional inventory entry
    // must match before the first byte is read.
    std::string read_observed(const std::string& relative_path, std::size_t maximum_bytes,
                              FileMetadata& verified, const FileMetadata* expected = nullptr) const;
    // Only for using an already audited parse in a provisional build.
    // A negative result requires the ordinary pinned read.
    static bool supports_recheck() noexcept;
    bool recheck(const std::string& path, const FileMetadata& expected) const;
private:
    std::string read_impl(const std::string& path, std::size_t maximum_bytes,
                          FileMetadata* verified, const FileMetadata* expected) const;
    struct Directory;
    std::unique_ptr<const Directory> directory_;
};

std::string read_execution_file(const fs::path& root, const std::string& relative_path,
                                std::size_t maximum_bytes);
std::string read_bounded_source_file(const fs::path& root, const std::string& relative_path, std::size_t maximum_bytes);
std::string read_execution_report_file(const fs::path& path, std::size_t maximum_bytes);

}  // namespace shin::context
