#include "generated_snapshot.h"

#include "context_internal.h"
#include "generated_io.h"
#include "project_files.h"
#include "snapshot_verification.h"
#include "source_glossary.h"

#ifdef _WIN32
#include "shin/windows/file.h"
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <cstdio>

namespace shin::context {
namespace {

class InputBuffer final : public std::streambuf {
public:
    explicit InputBuffer(std::string_view bytes) {
        // std::streambuf predates const input views; no output area is exposed.
        auto* begin = const_cast<char*>(bytes.data());
        setg(begin, begin, begin + bytes.size());
    }
protected:
    pos_type seekoff(off_type offset, std::ios_base::seekdir direction,
                     std::ios_base::openmode mode) override {
        if (mode != std::ios_base::in) return pos_type(off_type(-1));
        const auto size = static_cast<off_type>(egptr() - eback());
        off_type base = 0;
        if (direction == std::ios_base::cur) base = gptr() - eback();
        else if (direction == std::ios_base::end) base = size;
        else if (direction != std::ios_base::beg) return pos_type(off_type(-1));
        if (offset < -base || offset > size - base) return pos_type(off_type(-1));
        const auto position = base + offset;
        setg(eback(), eback() + position, egptr());
        return pos_type(position);
    }
    pos_type seekpos(pos_type position, std::ios_base::openmode mode) override {
        return seekoff(static_cast<off_type>(position), std::ios_base::beg, mode);
    }
};

} // namespace

#ifdef _WIN32
struct GeneratedSnapshot::Backing {
    windows::PrivateMapping storage;
    Backing() try : storage() {} catch (const std::exception&) {
        throw_index_error("snapshot-backing-unavailable", "Cannot create private temporary snapshot storage.");
    }
    void append(std::string_view bytes) {
        try { storage.append(bytes); }
        catch (const std::exception&) { throw_index_error("snapshot-backing-unavailable", "Cannot write private temporary snapshot storage."); }
    }
    void seal() {
        try { storage.seal(); }
        catch (const std::exception&) { throw_index_error("snapshot-backing-unavailable", "Cannot map private temporary snapshot storage."); }
    }
    std::string_view view(std::size_t offset, std::size_t length) const { return storage.view(offset, length); }
};
#else
struct GeneratedSnapshot::Backing {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file{std::tmpfile(), std::fclose};
#ifdef __APPLE__
    SnapshotMappings mappings;
#endif
    void* address = MAP_FAILED;
    std::size_t size = 0;

    Backing() {
        if (!file || ::fchmod(::fileno(file.get()), 0600) != 0 ||
            ::fcntl(::fileno(file.get()), F_SETFD, FD_CLOEXEC) != 0)
            throw_index_error("snapshot-backing-unavailable", "Cannot create private temporary snapshot storage.");
    }
    ~Backing() { if (address != MAP_FAILED) ::munmap(address, size); }
    void append(std::string_view bytes) {
        if (std::fwrite(bytes.data(), 1, bytes.size(), file.get()) != bytes.size())
            throw_index_error("snapshot-backing-unavailable", "Cannot write private temporary snapshot storage.");
        size += bytes.size();
    }
    void seal() {
        if (std::fflush(file.get()) != 0)
            throw_index_error("snapshot-backing-unavailable", "Cannot flush private temporary snapshot storage.");
        address = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, ::fileno(file.get()), 0);
        if (address == MAP_FAILED)
            throw_index_error("snapshot-backing-unavailable", "Cannot map private temporary snapshot storage.");
        // The unlinked inode is private and immutable; no publisher can truncate it.
        // Closing the last descriptor leaves cleanup to the mapping's lifetime.
        file.reset();
    }
    std::string_view view(std::size_t offset, std::size_t length) const {
        return {static_cast<const char*>(address) + offset, length};
    }
};
#endif

GeneratedSnapshot::GeneratedSnapshot() = default;
GeneratedSnapshot::~GeneratedSnapshot() = default;

std::shared_ptr<const GeneratedSnapshot> GeneratedSnapshot::load(RuntimeOptions options, SnapshotLoadLimits limits,
                                                                 const VerifiedSnapshot* observation) {
    return load_impl(std::move(options), limits, observation, nullptr);
}

std::shared_ptr<const GeneratedSnapshot> GeneratedSnapshot::load_for_qualification(
    RuntimeOptions options, SnapshotLoadLimits limits, VerifiedSnapshot& observation, const ReaderSourceAudit& audit) {
    return load_impl(std::move(options), limits, nullptr, &observation, audit);
}

std::shared_ptr<const GeneratedSnapshot> GeneratedSnapshot::load_impl(RuntimeOptions options, SnapshotLoadLimits limits,
    const VerifiedSnapshot* observation, VerifiedSnapshot* admission, const ReaderSourceAudit& audit) {
    if (options.force_source_scan || options.generated_snapshot || limits.maximum_file_bytes == 0 ||
        limits.maximum_payload_bytes == 0 || limits.maximum_file_bytes > limits.maximum_payload_bytes ||
        limits.maximum_payload_bytes > 1024ULL * 1024ULL * 1024ULL)
        throw_usage_error("invalid-snapshot-load", "Snapshot loading requires a bounded generated-index route.");
    options.root = fs::canonical(options.root);
    options.out_root = canonical_snapshot_root(options.out_root.string(), "snapshot output");
    options.force_index = true;
    auto lock = lock_index_for_read(options.out_root);
    auto backing = std::make_unique<Backing>();
    const auto append = [&](std::string_view bytes) { backing->append(bytes); };
    SnapshotMappings* mappings = nullptr;
#ifdef __APPLE__
    if (admission) mappings = &backing->mappings;
#endif
    std::optional<VerifiedSnapshot> loaded;
    if (!observation) {
        loaded = load_verified_snapshot(options.out_root, limits.maximum_payload_bytes, limits.maximum_file_bytes,
                                        append, audit, mappings);
        observation = &*loaded;
    } else {
        if (observation->out_root != options.out_root)
            throw_index_error("snapshot-route-mismatch", "Snapshot observation belongs to another output route.", false);
        std::set<std::string> paths;
        for (const auto& [path, fingerprint] : observation->fingerprints) {
            (void)fingerprint;
            paths.insert(path);
        }
        verify_snapshot_filesystem(options.out_root, paths);
    }
    const auto& verified = *observation;
    if (verified.generator_version != kGeneratorVersion || verified.profile != options.profile.id ||
        verified.profile_config_hash != profile_config_hash(options.profile))
        throw_index_error("snapshot-route-mismatch", "Snapshot generator or profile does not match the route.", false);
    (void)compact_lexical_manifest(verified.manifest);
    const auto terms = verified.files.find(std::string(kSourceGlossaryFile));
    if (verified.manifest.contains("source_glossary") != (terms != verified.files.end()) ||
        (terms != verified.files.end() && (verified.manifest.at("source_glossary") != kSourceGlossaryFormat ||
         !terms->second.bytes || terms->second.bytes > kGlossaryBytes)))
        throw_index_error("snapshot-manifest-invalid", "Invalid source glossary binding.", false);
    for (const auto& key : expected_generated_relative_files()) {
        if (key != (kGeneratedDir / "manifest.json").generic_string() && !verified.files.contains(key))
            throw_index_error("index-unavailable", "A complete generated index is required for resident loading.");
    }
    std::uintmax_t total = verified.manifest_content().size();
    if (total > limits.maximum_file_bytes || total > limits.maximum_payload_bytes)
        throw CliError("snapshot-memory-budget-exceeded", "resource", "Snapshot exceeds its memory budget.",
                       1, false, "Use a smaller snapshot or review the explicit load budget.");
    for (const auto& [key, entry] : verified.files) {
        (void)key;
        if (entry.bytes > limits.maximum_file_bytes || entry.bytes > limits.maximum_payload_bytes - total)
            throw CliError("snapshot-memory-budget-exceeded", "resource", "Snapshot exceeds its memory budget.",
                           1, false, "Use a smaller snapshot or review the explicit load budget.");
        total += entry.bytes;
    }
    auto result = std::shared_ptr<GeneratedSnapshot>(new GeneratedSnapshot());
    result->options_ = std::move(options);
    result->options_.lexical_manifest_cache.reset();
    result->options_.document_row_index_cache.reset();
    if (loaded) result->manifest_ = std::move(loaded->manifest);
    else result->manifest_ = verified.manifest;
    result->id_ = verified.snapshot_id;
    if (!loaded) {
        append(verified.manifest_content());
        for (const auto& [key, entry] : verified.files) {
            const auto actual = stream_snapshot_file(result->options_.out_root / key, entry.bytes, append);
            if (actual.content_hash != entry.content_hash)
                throw_index_error("snapshot-integrity-failed", "Loaded snapshot bytes do not match the manifest.");
        }
    }
    result->backing_ = std::move(backing);
    result->backing_->seal();
    std::size_t offset = verified.manifest_content().size();
    result->files_.emplace((kGeneratedDir / "manifest.json").generic_string(), result->backing_->view(0, offset));
    for (const auto& [key, entry] : verified.files) {
        const auto length = static_cast<std::size_t>(entry.bytes);
        const auto* mapped = mappings && mappings->contains(key) ? mappings->at(key).get() : nullptr;
        const auto bytes = mapped ? std::string_view(mapped, length) : result->backing_->view(offset, length);
        result->files_.emplace(key, bytes);
        if (key.ends_with(".index.tsv") && bytes.size() >= SparseRowOffsets::minimum_bytes)
            result->row_indexes_.try_emplace(key, bytes);
        if (!mapped) offset += length;
    }
    verify_manifest_bytes(result->options_.out_root, verified.manifest_content());
    result->payload_bytes_ = total;
    if (admission) {
        result->qualification_manifest_ = loaded->manifest_bytes;
        result->qualification_links_ = loaded->fingerprints.at((kGeneratedDir / "links.jsonl").generic_string());
        *admission = std::move(*loaded);
    }
    return result;
}

std::uintmax_t GeneratedSnapshot::cloned_bytes() const noexcept {
#ifdef __APPLE__
    return payload_bytes_ - backing_->size;
#else
    return 0;
#endif
}

bool GeneratedSnapshot::owns_link_observation(const VerifiedSnapshot& observation) const {
    if (observation.out_root != options_.out_root || observation.snapshot_id != id_ ||
        !observation.manifest_bytes || qualification_manifest_.lock() != observation.manifest_bytes)
        return false;
    const auto link = observation.fingerprints.find((kGeneratedDir / "links.jsonl").generic_string());
    return link != observation.fingerprints.end() && link->second.metadata == qualification_links_.metadata &&
        link->second.content_hash == qualification_links_.content_hash;
}

const ProjectIgnoreBinding& GeneratedSnapshot::declared_exclusions() const {
    std::call_once(exclusions_once_, [&] {
        exclusions_ = published_project_exclusions(options_.profile, manifest_);
    });
    return exclusions_;
}

IndexFreshness GeneratedSnapshot::unassessed_freshness() const {
    IndexFreshness result;
    result.status = "not-assessed";
    result.mode = "verified-generated-snapshot";
    result.snapshot_id = id_;
    result.source_count = static_cast<int>(manifest_.at("sources").size());
    result.notes.push_back("Generated snapshot integrity is verified; source freshness is not assessed.");
    return result;
}

std::string GeneratedSnapshot::relative_key(const fs::path& path) const {
    const auto relative = fs::absolute(path).lexically_normal().lexically_relative(options_.out_root);
    const auto key = relative.generic_string();
    if (!profile_relative_path_valid(key))
        throw_index_error("snapshot-path-outside-view", "Generated read lies outside the loaded snapshot.", false);
    return key;
}

std::string_view GeneratedSnapshot::file(const fs::path& path) const {
    const auto found = files_.find(relative_key(path));
    if (found == files_.end())
        throw_index_error("snapshot-file-not-loaded", "Generated artifact is not part of the loaded snapshot.", false);
    return found->second;
}

bool GeneratedSnapshot::contains(const fs::path& path) const {
    return files_.contains(relative_key(path));
}

std::optional<std::vector<RowOffset>> GeneratedSnapshot::row_offsets(
        const fs::path& path, const CandidateIds& ids) const {
    const auto found = row_indexes_.find(relative_key(path));
    if (found == row_indexes_.end()) return std::nullopt;
    return found->second.select(ids);
}

GeneratedInput::GeneratedInput(const RuntimeOptions& options, const fs::path& path)
    : std::istream(nullptr), snapshot_(options.generated_snapshot) {
    if (snapshot_) {
        buffer_ = std::make_unique<InputBuffer>(snapshot_->file(path));
        rdbuf(buffer_.get());
    } else {
        file_.open(path, std::ios::binary);
        rdbuf(file_.rdbuf());
        if (!file_) setstate(std::ios_base::failbit);
    }
}

GeneratedInput::~GeneratedInput() = default;

bool generated_file_exists(const RuntimeOptions& options, const fs::path& path) {
    return options.generated_snapshot ? options.generated_snapshot->contains(path) : fs::exists(path);
}

} // namespace shin::context
