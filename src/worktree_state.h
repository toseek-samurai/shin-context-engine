#pragma once

#include "context_types.h"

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

struct DoctorSourceAudit {
    std::size_t scanned_files = 0;
};

WorktreeInventory observe_worktree(const RuntimeOptions& options, DoctorSourceAudit* audit = nullptr,
                                   const std::function<bool()>& unchanged_source_membership = {});
void require_worktree_stable(const RuntimeOptions& options, const WorktreeInventory& inventory);
void require_worktree_metadata_stable(const RuntimeOptions& options, const WorktreeInventory& inventory);
std::string worktree_metadata_payload(const WorktreeInventory& inventory);
WorktreeMetadataObservation observe_worktree_metadata(const RuntimeOptions& options,
                                                       const std::function<void()>& checkpoint = {});
class Fnv1a64Hasher;
void hash_worktree_identity(Fnv1a64Hasher& hash, const RuntimeOptions& options, const WorktreeInventory& inventory);
std::string worktree_id(const RuntimeOptions& options, const WorktreeInventory& inventory);
bool worktree_observation_complete(const WorktreeInventory& inventory);
Json compare_worktree(const RuntimeOptions& options, const Json& manifest,
                      const WorktreeInventory& inventory, int detail_limit);

}  // namespace shin::context
