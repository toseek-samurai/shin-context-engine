#pragma once

#include "context_types.h"
#include "snapshot_audit.h"
#include "row_offsets.h"

namespace shin::context {

struct VerifiedSnapshot;
struct SourceGraph;
class ScannedSourceDirectory;

struct SnapshotLoadLimits {
    std::uintmax_t maximum_payload_bytes = 256ULL * 1024ULL * 1024ULL;
    std::uintmax_t maximum_file_bytes = 256ULL * 1024ULL * 1024ULL;
};

// Owns verified artifact bytes, never a publication lock or a reusable freshness proof.
class GeneratedSnapshot {
public:
    GeneratedSnapshot(const GeneratedSnapshot&) = delete;
    GeneratedSnapshot& operator=(const GeneratedSnapshot&) = delete;
    ~GeneratedSnapshot();
    // An observation can be reused within the same locked preparation.
    // Materialization still checks the layout, every copied byte and the manifest.
    static std::shared_ptr<const GeneratedSnapshot> load(
        RuntimeOptions options, SnapshotLoadLimits limits = {},
        const VerifiedSnapshot* observation = nullptr);
    // Capture fingerprints for cold admission while copying verified bytes once.
    // The returned snapshot owns the parsed manifest; observation retains its bytes and fingerprints.
    static std::shared_ptr<const GeneratedSnapshot> load_for_qualification(
        RuntimeOptions options, SnapshotLoadLimits limits, VerifiedSnapshot& observation,
        const ReaderSourceAudit& audit = {});
    // Admission can borrow decoded relations only from the same verified
    // load. A matching snapshot ID alone cannot establish that provenance.
    bool owns_link_observation(const VerifiedSnapshot& observation) const;

    const RuntimeOptions& options() const noexcept { return options_; }
    const Json& manifest() const noexcept { return manifest_; }
    // Only the declared directory list and digest are immutable. Callers
    // must still check the current rules at each access boundary.
    const ProjectIgnoreBinding& declared_exclusions() const;
    const ScannedSourceDirectory& scanned_sources() const;
    IndexFreshness unassessed_freshness() const;
    const std::string& id() const noexcept { return id_; }
    std::uintmax_t payload_bytes() const noexcept { return payload_bytes_; }
    // Logical payload in detached files, still charged to both load limits.
    std::uintmax_t cloned_bytes() const noexcept;
    std::string_view file(const fs::path& path) const;
    bool contains(const fs::path& path) const;
    std::optional<std::vector<RowOffset>> row_offsets(const fs::path& path,
                                                      const CandidateIds& ids) const;
    // The graph is an interpretation of this immutable publication only.
    // No current-file observations, grants or verification results are cached.
    friend std::shared_ptr<const SourceGraph> reader_source_graph(const RuntimeOptions&);

private:
    static std::shared_ptr<const GeneratedSnapshot> load_impl(
        RuntimeOptions options, SnapshotLoadLimits limits, const VerifiedSnapshot* observation,
        VerifiedSnapshot* admission, const ReaderSourceAudit& audit = {});
    GeneratedSnapshot();
    struct Backing;
    std::string relative_key(const fs::path& path) const;
    RuntimeOptions options_;
    Json manifest_;
    std::string id_;
    std::weak_ptr<const std::string> qualification_manifest_;
    FileFingerprint qualification_links_;
    std::unique_ptr<Backing> backing_;
    std::map<std::string, std::string_view> files_;
    std::map<std::string, SparseRowOffsets> row_indexes_;
    std::uintmax_t payload_bytes_ = 0;
    mutable std::once_flag exclusions_once_;
    mutable ProjectIgnoreBinding exclusions_;
    mutable std::once_flag graph_once_;
    mutable std::shared_ptr<const SourceGraph> graph_;
    mutable std::once_flag scanned_once_;
    mutable std::shared_ptr<const ScannedSourceDirectory> scanned_;
};

// An independent cursor over either the CLI file stream or shared immutable bytes.
class GeneratedInput : public std::istream {
public:
    GeneratedInput(const RuntimeOptions& options, const fs::path& path);
    ~GeneratedInput() override;
    GeneratedInput(const GeneratedInput&) = delete;
    GeneratedInput& operator=(const GeneratedInput&) = delete;
private:
    std::shared_ptr<const GeneratedSnapshot> snapshot_;
    std::unique_ptr<std::streambuf> buffer_;
    std::ifstream file_;
};

bool generated_file_exists(const RuntimeOptions& options, const fs::path& path);

} // namespace shin::context
