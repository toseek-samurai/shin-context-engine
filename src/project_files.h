#pragma once

#include "context_types.h"
#include "snapshot_audit.h"
#include <span>

namespace shin::context {

// Published paths use project-relative UTF-8 bytes on every platform.
inline constexpr std::size_t kMaxProjectPathBytes = 4096;
inline bool project_path_too_long(std::string_view path) noexcept {
    return path.size() > kMaxProjectPathBytes;
}

std::string read_project_text(const fs::path& root, const std::string& path, std::size_t maximum_bytes);
class SourceReadBatch;
std::string read_project_text(const SourceReadBatch& batch, const std::string& path, std::size_t maximum_bytes,
                              FileMetadata& verified, const FileMetadata* expected = nullptr);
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
class ProjectFileClassifications;

// Hand the preparing thread's bounded text/binary hints to one reader.
// This conveys no path membership, source bytes or permission to read.
std::shared_ptr<ProjectFileClassifications> take_project_classifications(const fs::path& root);
// Scheduling hint only. A cold walk benefits from waiting for the verified
// manifest to supply name hints. A warm walk already has its own hints.
bool has_large_project_classification(const fs::path& root);

struct ProjectFiles {
    // Request-local guesses only. A caller must independently verify the
    // complete inventory, the ordered hash vector and all selected bytes.
    using HashHints = std::vector<std::uint64_t>;
    static constexpr unsigned max_text_workers = 2;
    static constexpr std::size_t text_batch_bytes = 512 * 1024;
    struct VerifiedText {
        const std::string& path;
        const FileMetadata& metadata;
        const std::string& content;
        const std::string& content_hash;
    };
    using TextVisitor = std::function<void(std::span<const VerifiedText>)>;

    std::vector<std::string> documents;
    SourceFactPathResult sources;
    // Includes visitor reads. Local instrumentation only, never published.
    std::size_t classification_reads = 0;
    std::uintmax_t classification_bytes = 0;
    ProjectFileCounts omissions;
    ProjectIgnoreBinding exclusions;

    // Batches borrow verified text only for the duration of the call. If the
    // inventory is capped, its final sorted selection can differ from the visits.
    // An optional checkpoint can abort the scan by throwing. No caller
    // receives an incomplete selection.
    // Only active source verification opts into directory read-ahead.
    // Periodic metadata checks keep their serial directory walk.
    // A fingerprint pass can consume bytes already needed for classification.
    // It still owns a fresh read of every path not delivered to its visitor.
    enum class Scan { full, reconciliation, verification, fingerprint };
    static ProjectFiles scan(const Profile& profile, const fs::path& root, const TextVisitor& visit = {},
                             const std::function<void()>& checkpoint = {}, Scan mode = Scan::reconciliation,
                             const SnapshotSourceNames* name_hints = nullptr,
                             const std::function<void()>& progress = {},
                             ProjectFileClassifications* classifications = nullptr,
                             HashHints* hashes = nullptr);
    static bool is_document(const std::string& path);
    bool contains(const std::string& path) const;
    std::string link_status(const std::string& path) const;
    Json summary() const;
private:
    std::shared_ptr<const ProjectExclusions> exclusions_;
    fs::path root_;
};

} // namespace shin::context
