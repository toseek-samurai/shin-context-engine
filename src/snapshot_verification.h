#pragma once

#include "context_types.h"
#include "snapshot_audit.h"

namespace shin::context {

struct SnapshotFile {
    std::string path;
    std::uintmax_t bytes = 0;
    std::string content_hash;
};

struct VerifiedSnapshot {
    fs::path out_root;
    // A refresh admission can keep the verified bytes without retaining the
    // parsed manifest or making a second copy. Never shared across kits.
    std::shared_ptr<const std::string> manifest_bytes;
    const std::string& manifest_content() const {
        if (!manifest_bytes) throw std::logic_error("Missing verified manifest");
        return *manifest_bytes;
    }
    Json manifest = Json::object();
    std::string snapshot_id;
    std::string schema_version;
    std::string profile;
    std::string profile_config_hash;
    std::string generator_version;
    Json row_counts = Json::object();
    SnapshotSourceNames sources;
    SnapshotSourceNames source_facts;
    std::map<std::string, SnapshotFile> files;
    // Byte observations from this load, reusable only with matching metadata
    // and the same output root; callers still fence content before completion.
    std::map<std::string, FileFingerprint> fingerprints;
    // Opt-in writer input. Each worker fills a different slot during the
    // normal integrity pass. Available only after the whole load succeeds.
    std::string captured_facts, captured_terms;
};

fs::path canonical_snapshot_root(const std::string& value,
                                 const std::string& option);
// Stream a private generated artifact within its expected size. The caller
// checks the returned fingerprint against the admitted bytes before using a copy.
FileFingerprint stream_snapshot_file(
    const fs::path& path, std::uintmax_t expected_bytes,
    const std::function<void(std::string_view)>& consume);
// An ordered reader can accept large artifacts as private, read-only
// mappings. The ordinary stream receives all other bytes in order.
using SnapshotMappings = std::map<std::string, std::shared_ptr<const char>>;
VerifiedSnapshot load_verified_snapshot(
    const fs::path& out_root,
    std::uintmax_t maximum_payload_bytes = std::numeric_limits<std::uintmax_t>::max(),
    std::uintmax_t maximum_file_bytes = std::numeric_limits<std::uintmax_t>::max(),
    const std::function<void(std::string_view)>& consume = {},
    const ReaderSourceAudit& audit = {},
    SnapshotMappings* mappings = nullptr);
// Callers must reserve these reader slots. Ordered byte consumers always
// use load_verified_snapshot.
inline constexpr unsigned kRefreshSnapshotReaders = 4;
inline constexpr std::uintmax_t kConcurrentSnapshotBytes = 8 * 1024 * 1024;
// Each job owns one result slot. Serialize the completed set in the input
// order, irrespective of the order in which large artifacts were hashed.
void hash_snapshot_artifacts(const std::vector<std::uintmax_t>& sizes,
                             const std::function<void(std::size_t)>& hash_one);
// The caller keeps the bytes immutable until both readers have returned.
std::string hash_snapshot_artifact(std::string_view bytes, const std::function<void()>& consume);
// A large refresh may lend two of its four reader slots to independent
// source work on the caller's thread. If the callback did not run, the
// caller must still do that work. No unverified artifact is exposed.
VerifiedSnapshot load_refresh_snapshot(const fs::path& out_root,
                                       std::uintmax_t maximum_payload_bytes,
                                       std::uintmax_t maximum_file_bytes,
                                       const std::function<void()>& independent_audit = {},
                                       bool capture_segments = false);
std::vector<std::string> publication_paths(const Json& manifest);
void verify_snapshot_manifest_file(const fs::path& out_root);
void verify_manifest_bytes(const fs::path& out_root, std::string_view expected);
void verify_snapshot_filesystem(const fs::path& out_root, const std::set<std::string>& expected_files);
Json verified_snapshot_description(const VerifiedSnapshot& snapshot);

}  // namespace shin::context
