#pragma once

#include "context_types.h"

namespace shin::context {

// Published paths use project-relative UTF-8 bytes on every platform.
inline constexpr std::size_t kMaxProjectPathBytes = 4096;
inline bool project_path_too_long(std::string_view path) noexcept {
    return path.size() > kMaxProjectPathBytes;
}

std::string read_project_text(const fs::path& root, const std::string& path, std::size_t maximum_bytes);
ProjectIgnoreBinding published_project_exclusions(const Profile& profile, const Json& manifest);
void require_project_exclusions(const fs::path& root, const ProjectIgnoreBinding& expected);

bool observed_link_exists(bool automatic, const fs::path& root, const std::string& relative);

bool automatic_project_event_relevant(const fs::path& root, const std::string& relative, bool directory);

struct ProjectFileCounts {
    std::size_t excluded_entries = 0, binary_files = 0, oversized_files = 0;
    std::size_t overlong_paths = 0;
};

class ProjectExclusions;

struct ProjectFiles {
    using TextVisitor = std::function<void(const std::string&, const FileMetadata&, const std::string&)>;

    std::vector<std::string> documents;
    SourceFactPathResult sources;
    ProjectFileCounts omissions;
    ProjectIgnoreBinding exclusions;

    // A visitor sees current verified text for up to the file limit. If the
    // inventory is capped, its final sorted selection can differ from those visits.
    static ProjectFiles scan(const Profile& profile, const fs::path& root, const TextVisitor& visit = {});
    static bool is_document(const std::string& path);
    bool contains(const std::string& path) const;
    std::string link_status(const std::string& path) const;
    Json summary() const;
private:
    std::shared_ptr<const ProjectExclusions> exclusions_;
    fs::path root_;
};

} // namespace shin::context
