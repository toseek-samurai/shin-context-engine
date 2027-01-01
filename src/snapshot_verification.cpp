#include "context_internal.h"
#include "compact_terms.h"
#include "generated_io.h"
#include "snapshot_verification.h"
#include <future>
#ifdef __APPLE__
#include "private_clone_macos.h"
#include <cstring>
#include <sys/mman.h>
#endif

#ifdef _WIN32
#include "shin/windows/file.h"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace shin::context {
namespace {

constexpr std::size_t kMaxSnapshotFiles = 1024;
constexpr std::size_t kMaxSnapshotFilesystemEntries = 2048;
constexpr std::uintmax_t kMaxSnapshotManifestBytes = 64ULL * 1024ULL * 1024ULL;

#ifndef _WIN32
class ReadDescriptor {
public:
    explicit ReadDescriptor(int fd) : value(fd) {}
    explicit ReadDescriptor(const fs::path& path)
        : value(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)) {}
    ~ReadDescriptor() { if (value >= 0) ::close(value); }
    ReadDescriptor(const ReadDescriptor&) = delete;
    ReadDescriptor& operator=(const ReadDescriptor&) = delete;
    const int value;
};
#endif

void require_regular_snapshot_file(const fs::path& path,
                                   const std::string& label) {
    std::error_code error;
    const fs::file_status status = fs::symlink_status(path, error);
    if (error || !fs::is_regular_file(status) || fs::is_symlink(status)) {
        throw CliError("snapshot-file-invalid", "index",
                       label + " must be a non-symlink regular file: " + path.string(),
                       1, false,
                       "Rebuild and check the generated snapshot before comparing it.");
    }
}

bool generated_snapshot_path_valid(const std::string& path) {
    if (!profile_relative_path_valid(path)) {
        return false;
    }
    const std::string prefix = (kGeneratedDir / "").generic_string();
    return starts_with(path, prefix) && path.size() > prefix.size();
}

// Raw ownership verification can hash an earlier lexical artifact before
// rebuilding a project. Never stream that payload into a resident reader or
// authorize an old format under the current generator.
bool lexical_artifact_type(std::string_view type, std::string_view generator, bool loading) {
    if (type == kTermIndexFormat) return true;
    constexpr std::string_view prefix = "shin.lexical.v";
    if (loading || generator == kGeneratorVersion || !type.starts_with(prefix)) return false;
    const auto version = type.substr(prefix.size());
    constexpr auto current = kTermIndexFormat.substr(prefix.size());
    if (version.empty() || version.front() == '0' || version.find_first_not_of("0123456789") != version.npos)
        return false;
    return version.size() < current.size() || (version.size() == current.size() && version < current);
}

std::uintmax_t required_nonnegative_size(const Json& object,
                                         const std::string& field,
                                         const std::string& location) {
    const Json* value = find_json_field(object, field);
    if (value == nullptr || !value->is_number_integer()) {
        throw_index_error("snapshot-manifest-invalid",
                          location + "." + field +
                              " must be a non-negative integer.",
                          false);
    }
    try {
        if (value->is_number_unsigned()) {
            return value->get<std::uintmax_t>();
        }
        const long long parsed = value->get<long long>();
        if (parsed < 0) {
            throw std::out_of_range("negative");
        }
        return static_cast<std::uintmax_t>(parsed);
    } catch (const std::exception&) {
        throw_index_error("snapshot-manifest-invalid",
                          location + "." + field +
                              " is outside the supported range.",
                          false);
    }
}

SnapshotSourceNames load_manifest_entities(
    const Json& manifest,
    const std::string& field) {
    SnapshotSourceNames entities;
    const Json* rows = find_json_field(manifest, field);
    if (rows == nullptr || !rows->is_array()) {
        throw_index_error("snapshot-manifest-invalid",
                          "Generated manifest " + field + " must be an array.",
                          false);
    }
    for (const Json& row : *rows) {
        if (!row.is_object()) {
            throw_index_error("snapshot-manifest-invalid",
                              "Generated manifest " + field +
                                  " row must be an object.",
                              false);
        }
        auto path = json_string_value(row, "path");
        if (!profile_relative_path_valid(path) ||
            !entities.emplace(std::move(path), entities.size()).second) {
            throw_index_error("snapshot-manifest-invalid",
                              "Generated manifest " + field +
                                  " has an invalid or duplicate path.",
                              false);
        }
    }
    return entities;
}

std::set<std::string> enumerate_snapshot_files(const fs::path& out_root,
                                               const fs::path& generated_root) {
    std::set<std::string> files;
    std::error_code error;
    fs::recursive_directory_iterator entry(
        generated_root, fs::directory_options::none, error);
    const fs::recursive_directory_iterator end;
    if (error) {
        throw_index_error("snapshot-layout-unsafe",
                          "Cannot enumerate the generated snapshot directory.",
                          false);
    }
    std::size_t entries = 0;
    while (entry != end) {
        if (++entries > kMaxSnapshotFilesystemEntries) {
            throw CliError("snapshot-file-count-exceeded", "resource",
                           "Generated snapshot layout exceeds 2048 filesystem entries.",
                           1, false,
                           "Vacuum or rebuild the generated snapshot before comparing it.");
        }
        const fs::file_status status = entry->symlink_status(error);
        if (error || fs::is_symlink(status) ||
            (!fs::is_directory(status) && !fs::is_regular_file(status))) {
            throw_index_error(
                "snapshot-layout-unsafe",
                "Generated snapshot entries must be regular files or non-symlink directories.",
                false);
        }
        if (fs::is_regular_file(status)) {
            const std::string relative =
                entry->path().lexically_relative(out_root).generic_string();
            if (!generated_snapshot_path_valid(relative) ||
                !files.insert(relative).second) {
                throw_index_error(
                    "snapshot-layout-unsafe",
                    "Generated snapshot contains an invalid or duplicate filesystem path.",
                    false);
            }
        }
        entry.increment(error);
        if (error) {
            throw_index_error(
                "snapshot-layout-unsafe",
                "Cannot enumerate the complete generated snapshot directory.", false);
        }
    }
    return files;
}

}  // namespace

void verify_snapshot_manifest_file(const fs::path& out_root) {
    if (shin::generated_io::publication_in_progress(out_root)) {
        throw_index_error("publication-incomplete", "Generated snapshot publication requires writer recovery.");
    }
    for (const auto& relative : {fs::path("docs"), fs::path("docs/kb"), kGeneratedDir}) {
        std::error_code error;
        const auto status = fs::symlink_status(out_root / relative, error);
        if (error || fs::is_symlink(status) || !fs::is_directory(status))
            throw_index_error("snapshot-layout-unsafe", "Generated snapshot directories must not be symlinks.", false);
    }
    const fs::path generated_root = out_root / kGeneratedDir;
    const fs::path manifest = generated_root / "manifest.json";
    require_regular_snapshot_file(manifest, "Generated manifest");
    if (fs::file_size(manifest) > kMaxSnapshotManifestBytes) {
        throw CliError("snapshot-manifest-too-large", "resource",
                       "Generated snapshot manifest exceeds the 64 MiB limit.", 1, false,
                       "Rebuild or split the generated corpus before retrieval.");
    }
}

void verify_snapshot_filesystem(const fs::path& out_root, const std::set<std::string>& expected_files) {
    verify_snapshot_manifest_file(out_root);
    const fs::path generated_root = out_root / kGeneratedDir;
    if (enumerate_snapshot_files(out_root, generated_root) != expected_files) {
        throw_index_error("snapshot-integrity-bijection-failed",
                          "Generated filesystem entries and declared outputs do not form an exact bijection.", false);
    }
}

fs::path canonical_snapshot_root(const std::string& value,
                                 const std::string& option) {
    std::error_code error;
    const fs::path absolute = fs::absolute(value).lexically_normal();
    const fs::file_status status = fs::symlink_status(absolute, error);
    if (error || !fs::is_directory(status) || fs::is_symlink(status)) {
        throw_usage_error("invalid-snapshot-root",
                          option +
                              " must name an existing non-symlink output directory.");
    }
    const fs::path canonical = fs::canonical(absolute, error);
    if (error) {
        throw_usage_error("invalid-snapshot-root",
                          "Cannot canonicalize " + option + ".");
    }
    return canonical;
}

void hash_snapshot_artifacts(const std::vector<std::uintmax_t>& sizes,
                             const std::function<void(std::size_t)>& hash_one) {
    if (sizes.size() < 2 || *std::max_element(sizes.begin(), sizes.end()) < kConcurrentSnapshotBytes) {
        for (std::size_t i = 0; i < sizes.size(); ++i) hash_one(i);
        return;
    }
    std::vector<std::size_t> order;
    order.reserve(sizes.size());
    for (std::size_t i = 0; i < sizes.size(); ++i) order.push_back(i);
    std::sort(order.begin(), order.end(), [&](auto a, auto b) { return sizes[a] > sizes[b]; });
    parallel_for_indices(order.size(), [&](auto i) { hash_one(order[i]); }, kRefreshSnapshotReaders);
}

std::string hash_snapshot_artifact(std::string_view bytes, const std::function<void()>& consume) {
    if (bytes.size() < kConcurrentSnapshotBytes || worker_count_for_items(2) < 2) {
        consume();
        return fnv1a64(bytes);
    }
    // The future joins even when the writer throws. Neither task owns
    // another file, and the digest always covers the complete rendering.
    auto hash = std::async([bytes] { return fnv1a64(bytes); });
    consume();
    return hash.get();
}

namespace {
FileFingerprint read_snapshot_file(const fs::path& path, std::uintmax_t expected_bytes,
                                   const std::function<void(std::string_view)>& consume,
                                   [[maybe_unused]] std::shared_ptr<const char>* mapping) {
    const auto metadata = file_metadata(path);
    const auto changed = [] {
        throw_index_error("snapshot-integrity-failed", "Snapshot artifact changed while loading.");
    };
    if (metadata.byte_count != expected_bytes || expected_bytes > std::numeric_limits<std::size_t>::max())
        changed();
    Fnv1a64Hasher hash;
    const auto observe = [&](std::string_view bytes) {
        hash.update(bytes);
        if (consume) consume(bytes);
    };
#ifdef _WIN32
    windows::ReadFile input(path);
    const auto stamp = input.stamp();
    if (stamp.bytes != expected_bytes || stamp.volume != metadata.device_id || stamp.file != metadata.file_id)
        changed();
    input.stream(static_cast<std::size_t>(expected_bytes), observe);
#else
    const ReadDescriptor input(path);
    struct stat info{};
    if (input.value < 0 || ::fstat(input.value, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size < 0 || static_cast<std::uintmax_t>(info.st_size) != expected_bytes ||
        static_cast<std::uint64_t>(info.st_dev) != metadata.device_id ||
        static_cast<std::uint64_t>(info.st_ino) != metadata.file_id)
        changed();
    constexpr std::size_t block = 64 * 1024;
    std::array<char, block> buffer;
#ifdef __APPLE__
    const bool eligible = mapping && expected_bytes >= kConcurrentSnapshotBytes &&
        info.st_uid == ::geteuid() && info.st_nlink == 1 && (info.st_mode & 07777) == 0600;
    const ReadDescriptor copy(eligible ? private_reader_clone(input.value, changed) : -1);
    struct stat detached{};
    std::unique_ptr<char[]> comparison;
    if (copy.value >= 0) {
        if (::fstat(copy.value, &detached) || !S_ISREG(detached.st_mode) ||
            detached.st_dev != info.st_dev || detached.st_ino == info.st_ino || detached.st_nlink ||
            detached.st_uid != ::geteuid() || (detached.st_mode & 07777) != 0600 ||
            detached.st_size != info.st_size) changed();
        comparison = std::make_unique_for_overwrite<char[]>(block);
    }
#endif
    auto remaining = expected_bytes;
    while (remaining != 0) {
        const auto count = ::read(input.value, buffer.data(), std::min<std::uintmax_t>(remaining, buffer.size()));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) changed();
#ifdef __APPLE__
        if (comparison) {
            // Keep the original read and hash. Compare with bounded scratch
            // before mapping so unused pages never enter the reader's RSS.
            for (ssize_t done = 0; done < count;) {
                const auto n = ::read(copy.value, comparison.get() + done, static_cast<std::size_t>(count - done));
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) changed();
                done += n;
            }
            const auto length = static_cast<std::size_t>(count);
            if (std::memcmp(buffer.data(), comparison.get(), length) != 0) changed();
            hash.update({buffer.data(), length});
        } else
#endif
            observe(std::string_view(buffer.data(), static_cast<std::size_t>(count)));
        remaining -= static_cast<std::uintmax_t>(count);
    }
    ssize_t extra;
    do { extra = ::read(input.value, buffer.data(), 1); } while (extra < 0 && errno == EINTR);
    if (extra != 0) changed();
#ifdef __APPLE__
    if (comparison) {
        struct stat after{};
        if (::fstat(copy.value, &after) || after.st_size != detached.st_size || after.st_nlink ||
            after.st_ctimespec.tv_sec != detached.st_ctimespec.tv_sec ||
            after.st_ctimespec.tv_nsec != detached.st_ctimespec.tv_nsec) changed();
        const auto length = static_cast<std::size_t>(expected_bytes);
        void* address = ::mmap(nullptr, length, PROT_READ, MAP_PRIVATE, copy.value, 0);
        if (address == MAP_FAILED)
            throw_index_error("snapshot-backing-unavailable", "Cannot map a private snapshot artifact.");
        mapping->reset(static_cast<const char*>(address), [address, length](const char*) { ::munmap(address, length); });
    }
#endif
#endif
    if (file_metadata(path) != metadata) changed();
    return {metadata, hash.digest()};
}
} // namespace

FileFingerprint stream_snapshot_file(const fs::path& path, std::uintmax_t expected_bytes,
                                     const std::function<void(std::string_view)>& consume) {
    return read_snapshot_file(path, expected_bytes, consume, nullptr);
}

void verify_manifest_bytes(const fs::path& out_root, std::string_view expected) {
    const auto path = out_root / kGeneratedDir / "manifest.json";
    (void)stream_snapshot_file(path, expected.size(), [&](std::string_view bytes) {
        if (!expected.starts_with(bytes))
            throw_index_error("snapshot-integrity-failed", "Snapshot manifest changed while loading.");
        expected.remove_prefix(bytes.size());
    });
    if (!expected.empty())
        throw_index_error("snapshot-integrity-failed", "Snapshot manifest is incomplete.");
}

namespace {
VerifiedSnapshot verify_snapshot(const fs::path& out_root,
                                 std::uintmax_t maximum_payload_bytes,
                                 std::uintmax_t maximum_file_bytes,
                                 const std::function<void(std::string_view)>& consume,
                                 unsigned readers,
                                 const std::function<void()>& independent_audit = {},
                                 bool capture_segments = false,
                                 const ReaderSourceAudit& audit = {}, SnapshotMappings* mappings = nullptr) {
    if (shin::generated_io::publication_in_progress(out_root)) {
        throw CliError(
            "publication-incomplete", "index",
            "Generated snapshot publication is incomplete: " + out_root.string(),
            1, true,
            "Wait for the publisher or run vacuum --apply before comparing snapshots.");
    }
    const fs::path generated_root = out_root / kGeneratedDir;
    std::error_code generated_error;
    const fs::file_status generated_status =
        fs::symlink_status(generated_root, generated_error);
    if (generated_error || fs::is_symlink(generated_status) ||
        !fs::is_directory(generated_status)) {
        throw_index_error(
            "snapshot-layout-unsafe",
            "Generated snapshot root must be a non-symlink directory.", false);
    }
    const fs::path manifest_path = generated_root / "manifest.json";
    require_regular_snapshot_file(manifest_path, "Generated manifest");
    std::error_code manifest_size_error;
    const std::uintmax_t manifest_bytes =
        fs::file_size(manifest_path, manifest_size_error);
    if (manifest_size_error || manifest_bytes > kMaxSnapshotManifestBytes) {
        throw CliError("snapshot-manifest-too-large", "resource",
                       "Generated snapshot manifest exceeds the 64 MiB limit.", 1,
                       false,
                       "Rebuild or split the generated corpus before comparing it.");
    }
    if (manifest_bytes > maximum_payload_bytes || manifest_bytes > maximum_file_bytes)
        throw CliError("snapshot-memory-budget-exceeded", "resource", "Snapshot exceeds its load budget.",
                       1, false, "Use a smaller snapshot or review the explicit load budget.");
    std::uintmax_t payload_bytes = manifest_bytes;
    std::string manifest_content;
    manifest_content.reserve(static_cast<std::size_t>(manifest_bytes));
    auto manifest_observation = stream_snapshot_file(manifest_path, manifest_bytes,
        [&](std::string_view bytes) { manifest_content.append(bytes); });
    Json manifest = parse_json_text(manifest_content, manifest_path.string());
    if (!manifest.is_object() ||
        json_string_value(manifest, "schema_version") !=
            "shin.context.kb-enterprise.v1" ||
        json_string_value(manifest, "tool") != "shin-context") {
        throw_index_error(
            "snapshot-manifest-invalid",
            "Generated snapshot manifest has an unsupported schema or tool.", false);
    }
    const Json* integrity =
        find_json_field(manifest, "generated_file_integrity");
    const Json* files =
        integrity == nullptr ? nullptr : find_json_field(*integrity, "files");
    if (integrity == nullptr || !integrity->is_object() ||
        json_string_value(*integrity, "algorithm") != "fnv1a64" ||
        files == nullptr || !files->is_array()) {
        throw_index_error(
            "snapshot-integrity-missing",
            "Generated snapshot manifest has no supported file integrity table.",
            false);
    }
    if (files->size() > kMaxSnapshotFiles) {
        throw CliError("snapshot-file-count-exceeded", "resource",
                       "Generated snapshot integrity table exceeds 1024 files.", 1,
                       false, "Review the generated snapshot before comparing it.");
    }

    VerifiedSnapshot snapshot;
    snapshot.out_root = out_root;
    snapshot.snapshot_id = manifest_observation.content_hash;
    snapshot.schema_version = json_string_value(manifest, "schema_version");
    snapshot.profile = json_string_value(manifest, "profile");
    snapshot.fingerprints.emplace((kGeneratedDir / "manifest.json").generic_string(),
        std::move(manifest_observation));
    snapshot.profile_config_hash =
        json_string_value(manifest, "profile_config_hash");
    snapshot.generator_version = json_string_value(manifest, "generator_version");
    const Json* row_counts = find_json_field(manifest, "row_counts");
    if (snapshot.profile.empty() || snapshot.profile_config_hash.empty() ||
        snapshot.generator_version.empty() || row_counts == nullptr ||
        !row_counts->is_object()) {
        throw_index_error(
            "snapshot-manifest-invalid",
            "Generated snapshot manifest is missing profile or row-count metadata.",
            false);
    }
    for (auto row = row_counts->begin(); row != row_counts->end(); ++row) {
        (void)required_nonnegative_size(*row_counts, row.key(), "row_counts");
    }
    snapshot.row_counts = *row_counts;
    snapshot.sources = load_manifest_entities(manifest, "sources");
    snapshot.source_facts =
        load_manifest_entities(manifest, "source_fact_sources");

    const Json* outputs = find_json_field(manifest, "outputs");
    if (outputs == nullptr || !outputs->is_array()) {
        throw_index_error("snapshot-manifest-invalid",
                          "Generated manifest outputs must be an array.", false);
    }
    if (outputs->size() > kMaxSnapshotFiles + 1) {
        throw CliError("snapshot-file-count-exceeded", "resource",
                       "Generated snapshot declares more than 1025 outputs.", 1,
                       false, "Review the generated snapshot before comparing it.");
    }
    std::set<std::string> expected_integrity_paths;
    bool manifest_output_seen = false;
    for (const Json& output : *outputs) {
        if (!output.is_object()) {
            throw_index_error("snapshot-manifest-invalid",
                              "Generated manifest output must be an object.", false);
        }
        const std::string path = json_string_value(output, "path");
        const std::string type = json_string_value(output, "type");
        (void)required_nonnegative_size(output, "rows", "outputs");
        const bool lexical = path == (kGeneratedDir / "terms.lex").generic_string();
        const bool valid_type = lexical
            ? type == json_string_value(manifest, "term_index_format") &&
              lexical_artifact_type(type, snapshot.generator_version, static_cast<bool>(consume))
            : type == "json" || type == "jsonl" || type == "tsv";
        if (!generated_snapshot_path_valid(path) || !valid_type) {
            throw_index_error("snapshot-manifest-invalid",
                              "Generated manifest output is invalid.", false);
        }
        if (lexical && required_nonnegative_size(output, "rows", "outputs") !=
            required_nonnegative_size(*row_counts, "terms", "row_counts"))
            throw_index_error("snapshot-manifest-invalid", "Compact lexical row counts disagree.", false);
        if (path == (kGeneratedDir / "manifest.json").generic_string()) {
            if (manifest_output_seen || type != "json") {
                throw_index_error("snapshot-manifest-invalid",
                                  "Generated manifest output is duplicated.", false);
            }
            manifest_output_seen = true;
        } else if (!expected_integrity_paths.insert(path).second) {
            throw_index_error("snapshot-manifest-invalid",
                              "Generated output path is duplicated: " + path,
                              false);
        }
    }
    if (!manifest_output_seen) {
        throw_index_error("snapshot-manifest-invalid",
                          "Generated manifest does not declare itself.", false);
    }
    for (const Json& item : *files) {
        if (!item.is_object()) {
            throw_index_error(
                "snapshot-integrity-invalid",
                "Generated snapshot integrity entry must be an object.", false);
        }
        const std::string path = json_string_value(item, "path");
        const std::string expected_hash =
            json_string_value(item, "content_hash");
        const std::uintmax_t expected_bytes = required_nonnegative_size(
            item, "bytes", "generated_file_integrity.files");
        if (!generated_snapshot_path_valid(path) || expected_hash.empty()) {
            throw_index_error(
                "snapshot-integrity-invalid",
                "Generated snapshot integrity entry has invalid path, bytes, or hash.",
                false);
        }
        if (expected_bytes > maximum_file_bytes || expected_bytes > maximum_payload_bytes - payload_bytes)
            throw CliError("snapshot-memory-budget-exceeded", "resource",
                           "Generated artifact " + path + " declares " + std::to_string(expected_bytes) +
                           " bytes; per-artifact limit " + std::to_string(maximum_file_bytes) +
                           ", remaining snapshot budget " + std::to_string(maximum_payload_bytes - payload_bytes) + " bytes.",
                           1, false, "Use a smaller snapshot or review the explicit load budget.");
        payload_bytes += expected_bytes;
        if (!snapshot.files.emplace(path, SnapshotFile{path, expected_bytes, expected_hash}).second) {
            throw_index_error(
                "snapshot-integrity-invalid",
                "Generated snapshot integrity path is duplicated: " + path,
                false);
        }
    }
    std::set<std::string> actual_integrity_paths;
    for (const auto& [path, file] : snapshot.files) {
        (void)file;
        actual_integrity_paths.insert(path);
    }
    if (actual_integrity_paths != expected_integrity_paths) {
        throw_index_error(
            "snapshot-integrity-bijection-failed",
            "Generated outputs and integrity paths do not form an exact bijection.",
            false);
    }
    std::set<std::string> expected_files = expected_integrity_paths;
    expected_files.insert((kGeneratedDir / "manifest.json").generic_string());
    // Decide only after validating the complete manifest and both budgets.
    // Each reader holds one streaming buffer, regardless of artifact size.
    const bool concurrent = !consume && readers > 1 && snapshot.files.size() > 1 &&
        payload_bytes - manifest_bytes >= kConcurrentSnapshotBytes;
    if (consume || concurrent) {
        verify_snapshot_filesystem(out_root, expected_files);
        if (consume) consume(manifest_content);
    }
    // Segment retention uses the existing writer budget. An unrequested or
    // oversized load stays streaming, including every ordinary reader.
    const auto facts = (kGeneratedDir / "facts.jsonl").generic_string();
    const auto terms = (kGeneratedDir / "terms.lex").generic_string();
    constexpr std::uintmax_t capture_limit = 256ULL * 1024 * 1024;
    capture_segments = capture_segments && snapshot.files.contains(facts) && snapshot.files.contains(terms) &&
        snapshot.files.at(facts).bytes <= capture_limit &&
        snapshot.files.at(terms).bytes <= capture_limit - snapshot.files.at(facts).bytes;
    const auto verify_file = [&](const SnapshotFile& file) {
        const fs::path full_path = out_root / file.path;
        require_regular_snapshot_file(full_path, "Generated snapshot file");
        auto* buffer = !capture_segments ? nullptr : file.path == facts ? &snapshot.captured_facts :
            file.path == terms ? &snapshot.captured_terms : nullptr;
        if (buffer) buffer->reserve(static_cast<std::size_t>(file.bytes));
        std::shared_ptr<const char> mapping;
        auto actual = buffer ? stream_snapshot_file(full_path, file.bytes,
                                 [buffer](std::string_view bytes) { buffer->append(bytes); }) :
                               read_snapshot_file(full_path, file.bytes, consume, mappings ? &mapping : nullptr);
        if (actual.content_hash != file.content_hash)
            throw_index_error("snapshot-integrity-failed",
                              "Generated snapshot file does not match its manifest: " + file.path, false);
        if (mapping) mappings->emplace(file.path, std::move(mapping));
        return actual;
    };
    if (concurrent) {
        std::vector<const SnapshotFile*> order;
        order.reserve(snapshot.files.size());
        for (const auto& entry : snapshot.files) order.push_back(&entry.second);
        std::sort(order.begin(), order.end(), [](const auto* a, const auto* b) { return a->bytes > b->bytes; });
        std::vector<FileFingerprint> verified(order.size());
        const auto verify_slot = [&](std::size_t i) {
            verified[i] = verify_file(*order[i]);
        };
        // Keep the manifest, layout and size gates before either task. An
        // audit cannot read the provisional snapshot or publish its result.
        constexpr unsigned audit_readers = 2;
        if (independent_audit && readers == kRefreshSnapshotReaders &&
            worker_count_for_items(readers) == readers) {
            auto artifacts = std::async([&] {
                parallel_for_indices(order.size(), verify_slot, readers - audit_readers);
            });
            const ScopedWorkerLimit limit(audit_readers);
            independent_audit();
            artifacts.get();
        } else parallel_for_indices(order.size(), verify_slot, readers);
        for (std::size_t i = 0; i < order.size(); ++i)
            snapshot.fingerprints.emplace(order[i]->path, std::move(verified[i]));
    } else {
        const auto stream = [&] {
            for (const auto& [path, file] : snapshot.files)
                snapshot.fingerprints.emplace(path, verify_file(file));
        };
        // An ordered consumer has one writer. After the manifest, layout
        // and budget gates, the owner can independently audit live files.
        // It sees no artifact bytes or provisional fingerprints.
        if (consume && audit && payload_bytes - manifest_bytes >= kConcurrentSnapshotBytes &&
            worker_count_for_items(kRefreshSnapshotReaders) == kRefreshSnapshotReaders) {
            auto artifacts = std::async(stream);
            const ScopedWorkerLimit limit(2);
            audit(snapshot.snapshot_id, manifest_content, snapshot.source_facts);
            artifacts.get();
        } else stream();
    }
    verify_snapshot_filesystem(out_root, expected_files);
    if (concurrent) {
        for (const auto& [path, fingerprint] : snapshot.fingerprints)
            if (file_metadata(out_root / path) != fingerprint.metadata)
                throw_index_error("snapshot-integrity-failed", "Snapshot artifact changed while loading.");
    }
    snapshot.manifest_bytes = std::make_shared<const std::string>(std::move(manifest_content));
    snapshot.manifest = std::move(manifest);
    return snapshot;
}
} // namespace

VerifiedSnapshot load_verified_snapshot(const fs::path& out_root,
                                        std::uintmax_t maximum_payload_bytes,
                                        std::uintmax_t maximum_file_bytes,
                                        const std::function<void(std::string_view)>& consume,
                                        const ReaderSourceAudit& audit, SnapshotMappings* mappings) {
    SnapshotMappings pending;
    auto result = verify_snapshot(out_root, maximum_payload_bytes, maximum_file_bytes, consume, 1, {}, false,
                                  audit, mappings && consume ? &pending : nullptr);
    if (mappings) *mappings = std::move(pending);
    return result;
}

VerifiedSnapshot load_refresh_snapshot(const fs::path& out_root, std::uintmax_t maximum_payload_bytes,
                                       std::uintmax_t maximum_file_bytes,
                                        const std::function<void()>& independent_audit, bool capture_segments) {
    static_assert(kRefreshSnapshotReaders <= kMaxVerificationReaders);
    return verify_snapshot(out_root, maximum_payload_bytes, maximum_file_bytes, {}, kRefreshSnapshotReaders,
                           independent_audit, capture_segments);
}

Json verified_snapshot_description(const VerifiedSnapshot& snapshot) {
    return {
        {"out_root", snapshot.out_root.generic_string()},
        {"snapshot_id", snapshot.snapshot_id},
        {"schema_version", snapshot.schema_version},
        {"profile", snapshot.profile},
        {"profile_config_hash", snapshot.profile_config_hash},
        {"generator_version", snapshot.generator_version},
        {"integrity_status", "verified"},
        {"verified_file_count", snapshot.files.size()},
        {"row_counts", snapshot.row_counts}
    };
}

}  // namespace shin::context
