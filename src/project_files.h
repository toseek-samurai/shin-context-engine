#pragma once

#include "context_types.h"
#include <span>

namespace shin::context {

// Published paths use project-relative UTF-8 bytes on every platform.
inline constexpr std::size_t kMaxProjectPathBytes = 4096;
inline bool project_path_too_long(std::string_view path) noexcept {
    return path.size() > kMaxProjectPathBytes;
}

std::string read_project_text(const fs::path& root, const std::string& path, std::size_t maximum_bytes);
class SourceReadBatch;
std::string read_project_text(const SourceReadBatch& batch, const std::string& path, std::size_t maximum_bytes);
ProjectIgnoreBinding published_project_exclusions(const Profile& profile, const Json& manifest);
void require_project_exclusions(const fs::path& root, const ProjectIgnoreBinding& expected);

bool observed_link_exists(bool automatic, const fs::path& root, const std::string& relative);

// The scheduler does not load a profile or ignore files on each notification.
// Prune a subtree only when both discovery modes exclude the directory.
bool skip_common_project_directory(const std::string& name);
bool automatic_project_event_relevant(const fs::path& root, const std::string& relative, bool directory);

struct ProjectFileCounts {
    std::size_t excluded_entries = 0, binary_files = 0, oversized_files = 0;
    std::size_t overlong_paths = 0;
};

class ProjectExclusions;

struct ProjectFiles {
    static constexpr unsigned max_text_workers = 2;
    struct VerifiedText {
        const std::string& path;
        const FileMetadata& metadata;
        const std::string& content;
    };
    using TextVisitor = std::function<void(std::span<const VerifiedText>)>;

    std::vector<std::string> documents;
    SourceFactPathResult sources;
    ProjectFileCounts omissions;
    ProjectIgnoreBinding exclusions;

    // Batches borrow verified text only for the duration of the call. If the
    // inventory is capped, its final sorted selection can differ from the visits.
    // An optional checkpoint can abort the scan by throwing. No caller
    // receives an incomplete selection.
    enum class Scan { full, reconciliation };
    static ProjectFiles scan(const Profile& profile, const fs::path& root, const TextVisitor& visit = {},
                             const std::function<void()>& checkpoint = {}, Scan mode = Scan::full);
    static bool is_document(const std::string& path);
    bool contains(const std::string& path) const;
    std::string link_status(const std::string& path) const;
    Json summary() const;
private:
    std::shared_ptr<const ProjectExclusions> exclusions_;
    fs::path root_;
};

} // namespace shin::context
