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
private:
    struct Directory;
    std::unique_ptr<const Directory> directory_;
};

std::string read_execution_file(const fs::path& root, const std::string& relative_path,
                                std::size_t maximum_bytes);
std::string read_bounded_source_file(const fs::path& root, const std::string& relative_path, std::size_t maximum_bytes);
std::string read_execution_report_file(const fs::path& path, std::size_t maximum_bytes);

}  // namespace shin::context
