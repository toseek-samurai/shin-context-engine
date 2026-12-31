#pragma once

#include "context_types.h"
#include "snapshot_audit.h"
#include <memory_resource>
#include <utility>

namespace shin::context {

struct WorktreeSourceState {
    std::string path;
    std::string status;
    std::string content_hash;
    std::uintmax_t byte_count = 0;
    FileMetadata metadata;
    bool has_metadata = false;
    bool operator==(const WorktreeSourceState&) const = default;
};

struct WorktreeInventory {
    using Selection = std::map<std::string, WorktreeSourceState>;
    Selection documents;
    Selection source_facts;
    ProjectIgnoreBinding exclusions;
    int source_fact_candidate_files = 0;
    int source_fact_capped_files = 0;

    void require_selection(const std::vector<std::string>& selected_documents,
                           const SourceFactPathResult& facts, const ProjectIgnoreBinding& rules) const;

    // Visit the union once in path order. Pass both expectations for a
    // shared path so each fence can check the fields it depends on.
    template<class Visit>
    void for_each_file(Visit visit) const {
        auto doc = documents.begin();
        for (const auto& source : source_facts) {
            while (doc != documents.end() && doc->first < source.first) {
                visit(*doc, nullptr);
                ++doc;
            }
            const bool shared = doc != documents.end() && doc->first == source.first;
            visit(source, shared ? &doc->second : nullptr);
            if (shared) ++doc;
        }
        for (; doc != documents.end(); ++doc) visit(*doc, nullptr);
    }
};

// Canonically framed, process-local metadata. No source bodies or content hashes.
// An empty payload means the optional checkpoint could not be represented.
struct WorktreeMetadataObservation {
    std::string payload;
    std::vector<std::string> fact_paths;
};

// Optional diagnostics for a completed background scan. Classification
// includes binary files, but excludes rule files and generated artifacts.
struct MetadataScanStats {
    double selection_ms = 0;
    double stamps_ms = 0;
    std::size_t files = 0;
    std::size_t reads = 0;
    std::uintmax_t read_bytes = 0;
};

struct DoctorSourceAudit {
    std::size_t scanned_files = 0;
};

// Optional, single-observation input for a provisional build. No text or
// handles survive a read batch. Only the completing observer can fill this.
class CandidateReads {
public:
    using Digest = std::string (*)(const std::string&);
    explicit CandidateReads(Digest digest);
    CandidateReads(CandidateReads&&) = default;
    CandidateReads& operator=(CandidateReads&&) = default;
    // Detach before starting any workers. Even a failed build consumes it.
    CandidateReads take() { return std::exchange(*this, CandidateReads(digest_)); }
    struct Entry {
        FileMetadata metadata;
        std::string_view content_hash, sha256;
    };
    // Views last only through this handoff. An ordinal is a lookup hint,
    // never evidence that the path still belongs to the project.
    std::optional<Entry> find(const fs::path& root, std::string_view path,
                              std::size_t ordinal = std::string_view::npos) const;
    std::size_t reused_files = 0;
private:
    friend struct CandidateCapture;
    static constexpr std::size_t max_files = 32768, max_bytes = 4 * 1024 * 1024, digest_size = 64;
    struct Row {
        FileMetadata metadata;
        std::uint32_t offset;
        std::uint16_t path_size, hash_size;
    };
    std::string_view name(const Row& row) const {
        return std::string_view(bytes_).substr(row.offset, row.path_size);
    }
    Digest digest_;
    fs::path root_;
    std::pmr::string bytes_;
    std::pmr::vector<Row> rows_;
};

class ProjectFileClassifications;
// A cold audit can borrow names for directory lookups. It must still
// discover the live selection and read the content of every selected file.
// A source event can only request an early check of the stamps already
// collected. It cannot certify the inventory or replace a closing check.
WorktreeInventory observe_worktree(const RuntimeOptions& options, DoctorSourceAudit* audit = nullptr,
                                   const std::function<bool()>& unchanged_source_membership = {},
                                   const SnapshotSourceNames* name_hints = nullptr,
                                   CandidateReads* candidate = nullptr,
                                   const std::function<bool()>& source_event = {});
void require_worktree_stable(const RuntimeOptions& options, const WorktreeInventory& inventory);
void require_worktree_metadata_stable(const RuntimeOptions& options, const WorktreeInventory& inventory);
std::string worktree_metadata_payload(const WorktreeInventory& inventory);
// A checkpoint can modify a later entry. Preserve its observation order.
WorktreeMetadataObservation observe_worktree_metadata(const RuntimeOptions& options,
                                                       const std::function<void()>& checkpoint = {},
                                                       MetadataScanStats* stats = nullptr);
// The same complete observation for a waiting reader. There is no ordered
// callback, so independent directory probes and closing stamps can overlap.
WorktreeMetadataObservation observe_interactive_worktree_metadata(
    const RuntimeOptions& options, const std::function<void()>& progress = {},
    ProjectFileClassifications* classifications = nullptr, std::vector<std::uint64_t>* hashes = nullptr);
class Fnv1a64Hasher;
void hash_worktree_identity(Fnv1a64Hasher& hash, const RuntimeOptions& options, const WorktreeInventory& inventory);
std::string worktree_id(const RuntimeOptions& options, const WorktreeInventory& inventory);
bool worktree_observation_complete(const WorktreeInventory& inventory);
Json compare_worktree(const RuntimeOptions& options, const Json& manifest,
                      const WorktreeInventory& inventory, int detail_limit);

}  // namespace shin::context
