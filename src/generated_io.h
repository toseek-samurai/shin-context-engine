#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace shin::generated_io {

enum class LockMode {
    shared_existing,
    exclusive
};

enum class LockTarget {
    index,
    writer,
    ownership,
    freshness
};

class IndexLock {
public:
    IndexLock(const std::filesystem::path& out_root,
              LockMode mode,
              LockTarget target = LockTarget::index,
              const std::string& publisher = {});
    ~IndexLock();
    // Optional reads yield to an active publisher. Only lock contention
    // returns null. Unsafe paths, missing locks and IO errors remain errors.
    static std::unique_ptr<IndexLock> try_read(const std::filesystem::path& out_root);

    IndexLock(const IndexLock&) = delete;
    IndexLock& operator=(const IndexLock&) = delete;
    IndexLock(IndexLock&&) = delete;
    IndexLock& operator=(IndexLock&&) = delete;

private:
    IndexLock(const std::filesystem::path& out_root, LockMode mode, LockTarget target,
              const std::string& publisher, bool wait);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// A durable single-writer claim. Normal CLI writers cannot bypass it.
std::optional<std::string> publisher_owner(const std::filesystem::path& out_root);
void claim_publisher(const std::filesystem::path& out_root, const std::string& owner);
void release_publisher(const std::filesystem::path& out_root, const std::string& owner);

bool publication_in_progress(const std::filesystem::path& out_root);

std::optional<std::string> read_freshness_cache(const std::filesystem::path& out_root);
void write_freshness_cache(const std::filesystem::path& out_root, const std::string& content);

// The caller must hold the writer lock while recovering or publishing snapshots.
void recover_snapshot(const std::filesystem::path& out_root,
                      const std::filesystem::path& generated_relative_root);

void publish_snapshot(const std::filesystem::path& out_root,
                      const std::filesystem::path& generated_relative_root,
                      const std::map<std::string, std::string>& files);

// Optional private copy-on-write staging. No link ever aliases a published
// inode. Unavailable clones fall back to complete writes. Counts are logical
// bytes matched in the private copy, not physical volume allocation.
struct StagingReuse {
    std::uintmax_t files = 0, bytes = 0;
};
// Only inside the private directory supplied by publish_staged_snapshot.
StagingReuse stage_generated_file(const std::filesystem::path& stage,
                                  const std::filesystem::path& generated_relative_root,
                                  const std::string& path, const std::string& content,
                                  const std::filesystem::path& previous);
StagingReuse publish_snapshot_delta(const std::filesystem::path& out_root,
                                    const std::filesystem::path& generated_relative_root,
                                    const std::map<std::string, std::string>& files,
                                    const std::filesystem::path& previous);
bool clone_staged_file(const std::filesystem::path& source, const std::filesystem::path& target);

// Prepare and verify a private staging tree before the publication marker or
// active directory is changed. A failed preparation leaves the head intact.
void publish_staged_snapshot(const std::filesystem::path& out_root,
                             const std::filesystem::path& generated_relative_root,
                             const std::function<void(const std::filesystem::path&)>& prepare);

// Removes only the generated snapshot after proving it is still the snapshot
// inspected by the caller. Control locks remain available for a later rebuild.
void prune_snapshot(const std::filesystem::path& out_root,
                    const std::filesystem::path& generated_relative_root,
                    const std::string& expected_manifest_content);

} // namespace shin::generated_io
