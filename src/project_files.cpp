#include "project_files.h"
#include "context_internal.h"
#include "execution_io.h"
#include <simdjson/simdjson.h>
#include "project_ignore.h"
#ifdef __APPLE__
#include "project_leaf_macos.h"
#include "snapshot_verification.h"
#include <fcntl.h>
#include <future>
#include <sys/stat.h>
#endif

namespace shin::context {

class ProjectFileClassifications {
public:
    struct Entry {
        FileMetadata file;
        std::uint64_t hash;
        bool text;
        std::uint16_t relative_bytes;
    };
#ifdef __APPLE__
    using Table = std::map<std::string, Entry>;
#else
    using Table = std::unordered_map<std::string, Entry>;
#endif
    fs::path root;
    Table entries;
    // A progress callback can re-enter on the same thread. A failed
    // claim must fall back, including when the caller already owns it.
    struct Lease {
        explicit Lease(ProjectFileClassifications* hints, const fs::path& root)
            : held(hints && hints->root == root && !hints->busy_.test_and_set(std::memory_order_acquire)
                       ? hints : nullptr) {}
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        ~Lease() { if (held) held->busy_.clear(std::memory_order_release); }
        ProjectFileClassifications* const held;
    };
private:
    std::atomic_flag busy_{};
};

static thread_local ProjectFileClassifications::Table local_formats;
// Two full text batches warrant a warm walk alongside artifact checks.
// A cold walk waits for verified name hints before scheduling its reads.
static constexpr std::size_t text_batch_files = 256;
static constexpr std::size_t parallel_inventory_files = 2 * text_batch_files;

static auto under_root(const fs::path& root) {
    auto prefix = root.generic_string();
    if (!prefix.ends_with('/')) prefix += '/';
    return [prefix = std::move(prefix)](const auto& row) {
        return row.first.starts_with(prefix) && row.first.size() - prefix.size() == row.second.relative_bytes;
    };
}

bool has_large_project_classification(const fs::path& root) {
    if (local_formats.size() < parallel_inventory_files) return false;
    const auto owned = under_root(root);
    std::size_t count = 0;
    for (const auto& row : local_formats)
        if (owned(row) && ++count == parallel_inventory_files) return true;
    return false;
}

std::shared_ptr<ProjectFileClassifications> take_project_classifications(const fs::path& root) {
    auto result = std::make_shared<ProjectFileClassifications>();
    result->root = root;
    // A resident normally owns one project. Do not strand unrelated
    // entries in the reader when a caller has prepared multiple roots.
    const auto owned = under_root(root);
    if (std::all_of(local_formats.begin(), local_formats.end(), owned))
        result->entries.swap(local_formats);
    else {
        for (auto it = local_formats.begin(); it != local_formats.end();)
            if (owned(*it)) result->entries.insert(local_formats.extract(it++));
            else ++it;
    }
    return result;
}

namespace {

bool text_bytes(std::string_view bytes) {
    // UTF-8 sequences can straddle a block. Validate the whole span once,
    // then reduce independent ASCII control checks so they can vectorize.
    if (!simdjson::validate_utf8(bytes.data(), bytes.size())) return false;
    while (!bytes.empty()) {
        const auto block = bytes.substr(0, 4096);
        unsigned invalid = 0;
        for (const unsigned char ch : block)
            invalid |= ch < 0x20 && ch != '\t' && ch != '\n' && ch != '\r' && ch != '\f';
        if (invalid) return false;
        bytes.remove_prefix(block.size());
    }
    return true;
}

bool safe_project_path(const std::string& relative) {
    return profile_relative_path_valid(relative) && simdjson::validate_utf8(relative.data(), relative.size()) &&
        std::none_of(relative.begin(), relative.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}
bool skip_directory(const std::string& name) {
    static const std::set<std::string> configuration_dirs = {
        ".github", ".gitlab", ".circleci", ".buildkite", ".config", ".changeset", ".storybook", ".devcontainer", ".mvn"
    };
    if (name.starts_with('.')) return !configuration_dirs.contains(name);
    // Many projects keep their actual scripts in bin/. Classify the files.
    return name != "bin" && (should_skip_source_fact_dir(name) || name == "__pycache__" ||
        name == "cmakefiles" || name == "vcpkg_installed" || name == "deriveddata" ||
        name.ends_with(".app") || name.ends_with(".framework") || name.ends_with(".dsym"));
}

bool retool_layout(const std::string& path) {
    return path.starts_with("apps/") && (path.ends_with("/.positions") || path.ends_with("/.positions.json"));
}

bool managed_control_path(const std::string& path) {
    return shin_internal_control_path(path) || path == "docs/kb/generated" || path == "docs/machine/shin-profiles" ||
           path == "docs/machine/shin-project-adoption-v1.json" || path == "docs/machine/shin-context-engine-adoption-v1.json" ||
           path == "docs/shin-context-engine-adoption.json" || path == "docs/architecture/shin-context-engine-adoption.json";
}

bool sensitive_filename(const std::string& lower) {
    // Recognized project configuration still goes through the text checks.
    if (lower == ".gitlab-ci.yml" || lower == ".gitlab-ci.yaml" || lower == ".yamllint") return false;
    return lower.starts_with('.') || lower.starts_with("id_rsa") || lower.starts_with("id_ed25519") ||
        lower.starts_with("id_ecdsa") || lower == "credentials" || lower == "credentials.json" ||
        lower == "kubeconfig" || lower == "ntuser.dat";
}

bool never_index_file(const std::string& lower) {
    if (sensitive_filename(lower)) return true;
    static const std::set<std::string> opaque_types = {
        ".7z", ".a", ".apk", ".avi", ".bin", ".bmp", ".bz2", ".class", ".db", ".dll",
        ".dmg", ".dylib", ".ear", ".exe", ".gif", ".gz", ".icns", ".ico", ".jar",
        ".jpeg", ".jpg", ".jks", ".key", ".keystore", ".mov", ".mp3", ".mp4", ".msi",
        ".o", ".obj", ".p12", ".pdf", ".pem", ".pfx", ".png", ".pyc", ".so", ".sqlite",
        ".sqlite3", ".tar", ".tgz", ".tif", ".ttf", ".war", ".wasm", ".webp", ".woff",
        ".woff2", ".xz", ".zip"
    };
    return opaque_types.contains(extension_of(lower));
}

bool eligible_entry(const std::string& name, const std::string& relative, bool directory) {
    if (!safe_project_path(name) || managed_control_path(relative)) return false;
    if (retool_layout(relative)) return true;
    const auto lower = to_lower(name);
    return !(directory ? skip_directory(lower) : never_index_file(lower));
}

// Keep the format cache, selection and visitor dispatch on the enumerating thread.
class TextSelection {
    using Entry = ProjectFileClassifications::Entry;
    using Classifications = ProjectFileClassifications::Table;
    static_assert(kMaxProjectPathBytes <= std::numeric_limits<std::uint16_t>::max());
    struct Read {
        std::string path;
        FileMetadata metadata;
        bool known_text;
    };
    struct Pending {
        Read input;
        std::string bytes, content_hash;
        std::uint64_t hash = 0;
        bool text = false;
    };
    static constexpr std::size_t batch_bytes = ProjectFiles::text_batch_bytes;
    const fs::path& root;
    ProjectFiles& inventory;
    const ProjectFiles::TextVisitor& visit;
    const bool read_known_text;
    const std::size_t file_limit;
    Classifications& formats;
    std::vector<Pending> pending;
    std::vector<ProjectFiles::VerifiedText> selected;
    std::size_t bytes = 0;

    // Enumeration and reconciliation share one admission decision. Both
    // supply one component under an already validated parent.
    std::optional<ProjectExclusions::Decision> select(ProjectExclusions& rules, const std::string& name,
            const std::string& path, ProjectExclusions::Decision parent, bool directory, bool symlink,
            const Entry* classified = nullptr) {
        // With the exact absolute key, the suffix length also identifies the
        // root. Only the fixed filename policy can be reused across walks.
        const bool known_name = classified && !directory && classified->relative_bytes == path.size();
        if (symlink || (!known_name && !eligible_entry(name, path, directory))) {
            ++inventory.omissions.excluded_entries;
            return {};
        }
        const auto decision = rules.decide(path, directory, parent);
        if (decision.excluded && !(directory && rules.may_include_below(path, decision))) {
            ++inventory.omissions.excluded_entries;
            return {};
        }
        if (project_path_too_long(path)) {
            ++inventory.omissions.overlong_paths;
            return {};
        }
        if (directory && !decision.git_ignored) rules.enter_directory(path);
        return decision;
    }

    void accept(const std::string& path, const FileMetadata& metadata, bool text) {
        if (!text) { ++inventory.omissions.binary_files; return; }
        inventory.sources.paths.push_back(path);
        inventory.sources.text_bytes += metadata.byte_count;
    }
public:
    TextSelection(const fs::path& directory, ProjectFiles& selected,
                  const ProjectFiles::TextVisitor& visitor, ProjectFiles::Scan mode,
                  std::size_t maximum, Classifications& table)
        : root(directory), inventory(selected), visit(visitor),
          read_known_text(visitor && mode != ProjectFiles::Scan::fingerprint), file_limit(maximum), formats(table) {}

    void enumerate(ProjectExclusions& rules, std::size_t limit, const std::function<void()>& checkpoint) {
        struct Parent {
            ProjectExclusions::Decision decision;
            std::size_t prefix_size;
        };
        std::vector<Parent> parents(1);
        std::string relative;
        std::error_code ec;
        fs::recursive_directory_iterator it(root, ec), end;
        if (ec) throw_source_observation_error("enumerate-source-root", ec);
        std::size_t visited = 0;
        while (it != end) {
            if (checkpoint && visited++ % 64 == 0) checkpoint();
            parents.resize(static_cast<std::size_t>(it.depth()) + 1);
            relative.resize(parents.back().prefix_size);
            if (!relative.empty()) relative.push_back('/');
            const auto name = it->path().filename().generic_string();
            relative += name;
            const auto status = it->symlink_status(ec);
            if (ec) throw_source_observation_error("enumerate-source-entry", ec);
            const bool directory = fs::is_directory(status);
            const auto decision = select(rules, name, relative, parents.back().decision, directory, fs::is_symlink(status));
            if (!decision) it.disable_recursion_pending();
            else if (directory) parents.push_back({*decision, relative.size()});
            else if (fs::is_regular_file(status)) {
                const auto metadata = source_file_metadata(it->path(), "classify-project-file");
                if (metadata.byte_count > limit) ++inventory.omissions.oversized_files;
                else add(it->path(), relative, metadata);
            }
            it.increment(ec);
            if (ec) throw_source_observation_error("enumerate-source-entry", ec);
        }
        flush();
    }

    void add(const fs::path& absolute, const std::string& path, const FileMetadata& metadata) {
        // Repeated membership walks already have the full directory entry.
        // Only a matching stamp may reuse its text/binary classification.
#ifdef _WIN32
        const auto found = formats.find(absolute.generic_string());
#else
        const auto found = formats.find(absolute.native());
#endif
        const bool known = found != formats.end() && found->second.file == metadata;
        if (known && (!read_known_text || !found->second.text)) {
            accept(path, metadata, found->second.text);
            return;
        }
        queue({path, metadata, known});
    }

    void queue(Read file) {
        // Oversized batch members are always read alone under the file limit.
        if (!pending.empty() && file.metadata.byte_count > batch_bytes - bytes) flush();
        bytes += file.metadata.byte_count;
        pending.push_back({std::move(file), {}, {}});
        // A cold inventory needs the same bounded reads as a text visitor.
        // Cache hits still avoid I/O and the final selection is sorted before
        // applying the file cap, independent of which reads were deferred.
        if (pending.size() == text_batch_files || bytes >= batch_bytes) flush();
    }
#ifdef __APPLE__
    // Keep the same scratch budget as 48 separate 16-entry listings.
    // Small siblings can leave space for a wider directory in their batch.
    static constexpr std::size_t batch_limit = 48;
    static constexpr std::size_t listing_budget = batch_limit * 16;
    static constexpr std::size_t named_limit = 64;
    struct PendingDirectory {
        std::string path;
        ProjectExclusions::Decision decision;
        apfs::DirectoryState opening{};
    };

    struct DirectoryListing {
        fs::path directory;
        apfs::DirectoryState before{};
        std::size_t offset = 0;
        Classifications::const_iterator first;
        bool complete = false;

        // Only the owner may update the classification cache. Borrow its
        // current keys until both readers finish, including on early exit.
        bool probe(const Classifications& known, const VerifiedSnapshot* hints, const fs::path& root,
                   const PendingDirectory& pending, dev_t device, std::vector<apfs::Entry>& entries) {
            const auto& path = pending.path;
            directory = path.empty() ? root : root / path;
            before = pending.opening;
            if ((!before.generation && !before.read(directory, device)) || before.count > 32768 ||
                ::faccessat(AT_FDCWD, directory.c_str(), R_OK | X_OK, AT_EACCESS)) return false;
            complete = false;
            offset = entries.size();
            if (before.count > named_limit || before.count > listing_budget - offset) return true;
            if (hints) {
                // Only use the keys. Neither a digest nor absence from the
                // manifest can establish the type or existence of an entry.
                const auto prefix = path.empty() ? std::string{} : path + '/';
                const auto& names = hints->source_facts;
                complete = named_children(names, names.lower_bound(prefix), prefix, entries);
            } else {
                const auto prefix = directory.native() + '/';
                first = known.lower_bound(prefix);
                complete = named_children(known, first, prefix, entries);
            }
            if (!complete) entries.resize(offset);
            return true;
        }

        // Check the whole prediction against the live count before issuing
        // any named lookups. Mixed directories often contain excluded files.
        // An incomplete prediction must go straight to enumeration.
        template<class Names>
        bool named_children(const Names& known, typename Names::const_iterator it, const std::string& prefix,
                            std::vector<apfs::Entry>& entries) const {
            struct Child { const std::string* key; std::size_t end; };
            std::array<Child, named_limit> children;
            for (std::size_t i = 0; i < before.count; ++i) {
                if (it == known.end() || !it->first.starts_with(prefix)) return false;
                const auto& key = it->first;
                const auto slash = key.find('/', prefix.size());
                children[i] = {&key, std::min(slash, key.size())};
                if (slash == std::string::npos) ++it;
                else {
                    // Skip descendants. A stale file hint and a directory
                    // with the same name cannot both pass the type checks.
                    auto upper = key.substr(0, slash);
                    upper += '0'; // first key beyond the "name/" subtree
                    it = known.lower_bound(upper);
                }
            }
            if (it != known.end() && it->first.starts_with(prefix)) return false;
            // Keys stay immutable until the helper joins. A matching count
            // never substitutes for checking spelling, type and attributes.
            for (std::size_t i = 0; i < before.count; ++i) {
                const auto [key, end] = children[i];
                const auto name = std::string_view(*key).substr(prefix.size(), end - prefix.size());
                const bool child_dir = end < key->size();
                const auto lookup = [&](const std::string& full) {
                    return apfs::named_entry(full, name, before.device, entries.emplace_back(), child_dir) &&
                        entries.back().directory() == child_dir;
                };
                if constexpr (std::is_same_v<Names, Classifications>) {
                    if (child_dir) {
                        if (!lookup(key->substr(0, end))) return false;
                    } else if (!lookup(*key)) return false;
                } else {
                    // Look up exactly one safe component under a directory
                    // already selected by this walk, even for malformed hints.
                    if (name.empty() || name.size() > NAME_MAX || name == "." || name == ".." ||
                        name.find('\0') != name.npos || !lookup((directory.native() + '/').append(name))) return false;
                }
            }
            return true;
        }
    };

    struct Probe { PendingDirectory directory; DirectoryListing listing; };

    // Overlap small, named lookups only for directories already admitted
    // by the current walk. The owner handles all rules and closing checks.
    template<class Consume>
    bool walk_directories(dev_t device, const Classifications& known, const VerifiedSnapshot* hints,
                          ProjectFiles::Scan mode, Consume consume) const {
        // Concurrent scans share just one optional helper per process.
        static std::mutex helper;
        std::unique_lock slot(helper, std::defer_lock);
        const bool assist = mode == ProjectFiles::Scan::verification &&
            (hints ? hints->source_facts.size() : known.size()) >= parallel_inventory_files &&
            worker_count_for_items(2) > 1 && slot.try_lock();
        std::vector<PendingDirectory> directories(1);
        // Keep at most 96 small listings across both batches. The owner can
        // close a completed batch while the helper probes the next one.
        std::vector<Probe> ready, pending;
        std::vector<apfs::Entry> ready_entries, pending_entries;
        std::vector<apfs::Entry> local_entries;
        DirectoryListing local;
        while (!directories.empty() || !ready.empty()) {
            // Leave some lookups to the owner alongside its rule checks.
            // Narrow trees and serial scans take one directory at a time.
            const auto count = assist && directories.size() >= 12
                ? std::min(batch_limit, directories.size() * 3 / 4) : 0;
            const auto local_count = std::min(directories.size() - count,
                                               std::max<std::size_t>(1, count / 2));
            pending.resize(count);
            pending_entries.clear();
            std::future<bool> result;
            if (count) {
                pending_entries.reserve(listing_budget);
                for (auto& probe : pending) {
                    probe.directory = std::move(directories.back());
                    directories.pop_back();
                }
                result = std::async([&] {
                    for (auto& probe : pending)
                        if (!probe.listing.probe(known, hints, root, probe.directory, device, pending_entries))
                            return false;
                    return true;
                });
            }
            // Both batches count against the directory limit. The future
            // joins before either buffer can be reused, even on cancellation.
            for (std::size_t i = 0; i < ready.size(); ++i) {
                const auto& probe = ready[i];
                if (!consume(probe.directory, probe.listing, ready_entries, directories, count + ready.size() - i - 1))
                    return false;
            }
            for (std::size_t i = 0; i < local_count; ++i) {
                auto next = std::move(directories.back());
                directories.pop_back();
                local_entries.clear();
                if (!local.probe(known, hints, root, next, device, local_entries) ||
                    !consume(next, local, local_entries, directories, count)) return false;
            }
            if (count && !result.get()) return false;
            ready.swap(pending);
            ready_entries.swap(pending_entries);
        }
        return true;
    }

    // Only an exact, independently confirmed tree can take this path.
    // Otherwise discard the provisional selection and use normal discovery.
    bool reconcile(dev_t device, ProjectExclusions& rules, std::size_t limit, ProjectFiles::Scan mode,
                   const VerifiedSnapshot* hints, const std::function<void()>& progress) {
        const auto prefix_key = root.native() + '/';
        const auto& known = formats;
        const auto first = known.lower_bound(prefix_key);
        if (first != known.end() && first->first.starts_with(prefix_key)) hints = nullptr;
        else if (!hints || !visit || mode != ProjectFiles::Scan::verification ||
                 hints->source_facts.size() < parallel_inventory_files || hints->source_facts.size() > 65536) return false;
        // A failed directory proof restarts from the root. Never expose a
        // provisional file to the visitor, or retain any source bytes here.
        std::vector<Read> reads;
        std::size_t path_bytes = 0;
        std::vector<apfs::Entry> bulk;
        std::size_t visited = 0;
        const auto consume = [&](const PendingDirectory& pending_dir, const DirectoryListing& item,
                                 std::span<const apfs::Entry> batch,
                                 std::vector<PendingDirectory>& directories, std::size_t in_flight) {
            // A scheduling callback can abort the walk. It observes no
            // entries and runs only on the owner, never in a helper.
            if (progress && visited++ % 64 == 0) progress();
            const auto& relative = pending_dir.path;
            const auto& directory = item.directory;
            const auto& before = item.before;
            // Only the owner opens a directory stream. Share one buffer
            // across wide directories and incomplete predictions.
            if (!item.complete && !apfs::enumerate(directory, before, bulk, progress)) return false;
            const auto entries = item.complete ? batch.subspan(item.offset, before.count)
                                               : std::span<const apfs::Entry>(bulk);
            auto absolute = directory.native() + '/';
            const auto prefix = absolute.size();
            auto path = relative.empty() ? std::string{} : relative + '/';
            const auto relative_prefix = path.size();
            auto next = item.complete && !hints ? item.first : known.end();
            for (const auto& row : entries) {
                path.resize(relative_prefix);
                path += row.name;
                const Entry* classified = nullptr;
                if (!row.directory() && !hints) {
                    // Sibling names normally occur in the same order in
                    // the classification map. Validate the full key even
                    // when the next entry looks like a match.
                    absolute.resize(prefix);
                    absolute += row.name;
                    if (next == known.end() || next->first != absolute) next = known.find(absolute);
                    if (next != known.end()) {
                        classified = &next->second;
                        ++next;
                    }
                }
                const auto decision = select(rules, row.name, path, pending_dir.decision, row.directory(), false, classified);
                if (!decision) continue;
                if (const auto* opening = row.opening()) {
                    if (directories.size() + in_flight >= 4096) return false;
                    directories.push_back({path, *decision, *opening});
                } else if (row.file().byte_count > limit) {
                    ++inventory.omissions.oversized_files;
                } else {
                    const bool matched = classified && classified->file == row.file();
                    if (matched && (!read_known_text || !classified->text))
                        accept(path, row.file(), classified->text);
                    else {
                        path_bytes += path.size();
                        if (reads.size() == 65536 || path_bytes > 4 * 1024 * 1024) return false;
                        reads.push_back({path, row.file(), matched});
                    }
                }
            }
            apfs::DirectoryState after{};
            return after.read(directory, device) && std::memcmp(&before, &after, sizeof before) == 0;
        };
        if (!walk_directories(device, known, hints, mode, consume)) return false;
        // Changed or new entries and every audited text file still take
        // the pinned, bounded reader and independent final stamp check.
        for (auto& file : reads) queue(std::move(file));
        flush();
        return true;
    }
#endif

    void flush() {
        if (pending.empty()) return;
        const SourceReadBatch batch(root);
        inventory.classification_reads += pending.size();
        inventory.classification_bytes += bytes;
        // A few large sources can fill the byte budget before the count
        // threshold. Divide that work within the same two-reader ceiling.
        const auto grain = read_known_text && bytes >= batch_bytes / 2 ? 1u : 24u;
        const auto workers = std::min(ProjectFiles::max_text_workers, worker_count_for_items(pending.size(), grain));
        const bool deliver = visit && inventory.sources.paths.size() < file_limit;
        parallel_for_indices(pending.size(), [&](std::size_t index) {
            auto& item = pending[index];
            const auto& input = item.input;
            try {
                FileMetadata verified;
                item.bytes = batch.read_observed(input.path, input.metadata.byte_count, verified, &input.metadata);
            } catch (const CliError& error) {
                if (error.code() != "execution-input-too-large") throw;
                throw_source_changed_during_verification("classify-project-file");
            }
            item.text = text_bytes(item.bytes);
            if (item.text && (deliver || !input.known_text)) {
                Fnv1a64Hasher hash;
                hash.update(item.bytes);
                item.hash = hash.value();
                if (deliver) item.content_hash = hash.digest();
            }
        }, workers);
        for (const auto& item : pending) {
            const auto& [path, metadata, known_text] = item.input;
            // A matching classification saves only the cache write. The
            // pinned read, text check and fingerprint above are always fresh.
            if (!known_text || !item.text) {
                if (formats.size() >= 65536) formats.clear();
                formats.insert_or_assign((root / path).generic_string(),
                    Entry{metadata, item.hash, item.text, static_cast<std::uint16_t>(path.size())});
            }
            if (deliver && item.text && inventory.sources.paths.size() < file_limit)
                selected.push_back({path, metadata, item.bytes, item.content_hash});
            accept(path, metadata, item.text);
        }
        if (!selected.empty()) {
            visit(selected);
            selected.clear();
        }
        pending.clear();
        bytes = 0;
    }
};
} // namespace

static std::string require_text(std::string content) {
    if (!text_bytes(content)) throw_source_changed_during_verification("read-project-text");
    return content;
}

std::string read_project_text(const fs::path& root, const std::string& path, std::size_t maximum_bytes) {
    return require_text(read_bounded_source_file(root, path, maximum_bytes));
}

std::string read_project_text(const SourceReadBatch& batch, const std::string& path, std::size_t maximum_bytes,
                              FileMetadata& verified, const FileMetadata* expected) {
    return require_text(batch.read_observed(path, maximum_bytes, verified, expected));
}

ProjectIgnoreBinding published_project_exclusions(const Profile& profile, const Json& manifest) {
    const auto* files = find_json_field(manifest, "project_files");
    if (!files && !profile.automatic_project_files) return {};
    if (!files || !profile.automatic_project_files)
        throw_index_error("project-exclusions-changed", "Publication is missing the active project selection binding.");
    return ProjectIgnoreBinding::from_summary(*files);
}

void require_project_exclusions(const fs::path& root, const ProjectIgnoreBinding& expected) {
    SHIN_BRIEF_PHASE(exclusions);
    if (!expected.current(root))
        throw_index_error("project-exclusions-changed", "The selected project exclusions changed. Refresh the index.");
}

bool ProjectFiles::is_document(const std::string& path) {
    const auto extension = extension_of(path);
    if (extension == ".md" || extension == ".mdc" || extension == ".markdown" ||
        extension == ".adoc" || extension == ".rst") return true;
    return path.starts_with("docs/") && (extension == ".json" || extension == ".jsonl" ||
        extension == ".yaml" || extension == ".yml");
}

bool ProjectFiles::contains(const std::string& path) const {
    return std::binary_search(sources.paths.begin(), sources.paths.end(), path);
}

std::string ProjectFiles::link_status(const std::string& path) const {
    if (project_path_too_long(path)) return "outside-scope";
    if (path == "." || contains(path)) return "ok";
    const auto relative = fs::path(path).lexically_normal();
    if (!safe_project_path(path) || relative.generic_string() != path) return "outside-scope";
    fs::path parent;
    ProjectExclusions::Decision decision;
    for (const auto& component : relative) {
        parent /= component;
        const auto candidate = parent.generic_string();
        std::error_code ec;
        const bool directory = parent != relative || fs::is_directory(fs::symlink_status(root_ / parent, ec));
        if (managed_control_path(candidate) ||
            (directory && !retool_layout(candidate) && skip_directory(to_lower(component.string())))) return "outside-scope";
        decision = exclusions_->decide(candidate, directory, decision);
        if (decision.excluded && (parent == relative || !exclusions_->may_include_below(candidate, decision))) return "outside-scope";
    }
    if (!retool_layout(path) && sensitive_filename(to_lower(relative.filename().string()))) return "outside-scope";
    // Documentation may refer to an image, binary, or empty directory. Its
    // existence is a dependency; do not read or index the asset's bytes.
    return observed_link_exists(true, root_, path) ? "ok" : "broken";
}

bool observed_link_exists(bool automatic, const fs::path& root, const std::string& relative) {
    if (!automatic) return fs::exists(root / relative);
    if (relative == ".") return true;
    if (project_path_too_long(relative) || !safe_project_path(relative)) return false;
#if defined(__APPLE__) && defined(AT_SYMLINK_NOFOLLOW_ANY)
    // Darwin can reject a symlink in any ancestor in the same system call.
    // A symlink at the leaf can still yield its own mode. Never accept it.
    // Every dependency is observed again at each verification boundary.
    const auto target = root / relative;
    if (target.native().size() < PATH_MAX) {
        struct stat info {};
        if (::fstatat(AT_FDCWD, target.c_str(), &info, AT_SYMLINK_NOFOLLOW_ANY) == 0)
            return S_ISREG(info.st_mode) || S_ISDIR(info.st_mode);
        const int error = errno;
        if (error == ENOENT || error == ENOTDIR) return false;
        if (error != ELOOP)
            throw_source_observation_error("verify-source-metadata", std::error_code(error, std::generic_category()));
        // ELOOP can also refer to a system alias above the supplied root
        // (for example /var). Check each relative component individually
        // below. A symlink anywhere in the document path is still denied.
    }
#endif
    fs::path path = root;
    fs::file_status status;
    for (const auto& component : fs::path(relative)) {
        path /= component;
        std::error_code ec;
        status = fs::symlink_status(path, ec);
        if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) return false;
        if (ec) throw_source_observation_error("verify-source-metadata", ec);
        if (!fs::exists(status) || fs::is_symlink(status)) return false;
    }
    return fs::is_directory(status) || fs::is_regular_file(status);
}

Json ProjectFiles::summary() const {
    return {{"selection", "automatic-project-text"}, {"exclusion_revision", exclusions.revision},
            {"excluded_entries", omissions.excluded_entries}, {"oversized_files", omissions.oversized_files},
            {"overlong_paths", omissions.overlong_paths}, {"max_path_bytes", kMaxProjectPathBytes},
            {"binary_files", omissions.binary_files}};
}

bool skip_common_project_directory(const std::string& name) {
    return should_skip_source_fact_dir(name) && skip_directory(to_lower(name));
}

bool automatic_project_event_relevant(const fs::path& root, const std::string& relative, bool directory) {
    if (to_lower(relative) == ".shinignore") return true;
    if (!safe_project_path(relative)) return false;
    const fs::path path(relative);
    const bool git_control = to_lower(path.filename().string()) == ".gitignore";
    // A rule file can govern shorter siblings even when its own name is too long.
    if (!git_control && project_path_too_long(relative)) return false;
    fs::path parent;
    for (const auto& component : path) {
        parent /= component;
        const auto candidate = parent.generic_string();
        if (git_control && parent == path) break;
        if (managed_control_path(candidate) || (!retool_layout(candidate) &&
            ((directory || parent != path) ? skip_directory(to_lower(component.string()))
                                           : never_index_file(to_lower(component.string()))))) return false;
    }
    // Use the same decision as the scanner. A rule edit is itself relevant,
    // including when it makes a previously excluded file visible.
    try {
        ProjectExclusions rules(root);
        ProjectExclusions::Decision decision;
        parent.clear();
        for (const auto& component : path) {
            parent /= component;
            if (git_control && parent == path) return !decision.git_ignored;
            const auto candidate = parent.generic_string();
            const bool is_dir = directory || parent != path;
            decision = rules.decide(candidate, is_dir, decision);
            if (decision.excluded && !(is_dir && rules.may_include_below(candidate, decision))) return false;
            if (parent != path && !decision.git_ignored) rules.enter_directory(candidate);
        }
    } catch (const CliError&) { return true; }
    return true;
}

ProjectFiles ProjectFiles::scan(const Profile& profile, const fs::path& root, const TextVisitor& visit,
                                const std::function<void()>& checkpoint, Scan mode,
                                [[maybe_unused]] const VerifiedSnapshot* name_hints,
                                const std::function<void()>& progress, ProjectFileClassifications* classifications,
                                HashHints* hashes) {
    if (hashes) hashes->clear();
    if (profile.source_fact_roots != std::vector<std::string>{"."} ||
        !profile.document_include_prefixes.empty() || !profile.document_exclude_prefixes.empty())
        throw CliError("conflicting-project-selection", "configuration", "Automatic selection requires the project root and its exclusion rules.",
                       1, false, "Use the bundled policy and place any additional excluded paths in .shinignore.");
    if (profile.source_fact_max_file_bytes <= 0 || profile.source_fact_max_files <= 0)
        throw CliError("invalid-project-limits", "configuration", "Automatic indexing requires positive file and byte limits.",
                       1, false, "Check the installed engine policy.");
    ProjectFiles inventory;
    inventory.root_ = root;
    auto rules = std::make_shared<ProjectExclusions>(root);
    inventory.exclusions_ = rules;
    const auto limit = static_cast<std::size_t>(profile.source_fact_max_file_bytes);
    const auto file_limit = static_cast<std::size_t>(profile.source_fact_max_files);
    // Reentrant callbacks and concurrent observations can always use the
    // normal thread-local path. A private map has exactly one writer.
    const ProjectFileClassifications::Lease lease(classifications, root);
    auto& formats = lease.held ? lease.held->entries : local_formats;
    TextSelection selection(root, inventory, visit, mode, file_limit, formats);
    bool verified = false;
#ifdef __APPLE__
    if (mode != Scan::full && !checkpoint) {
        if (const auto device = apfs::local_device(root)) {
            const auto walk = mode == Scan::fingerprint ? Scan::verification : mode;
            verified = selection.reconcile(*device, *rules, limit, walk, name_hints, progress);
            if (!verified) {
                // No file data was read or delivered. Drop every part of the
                // tentative walk, including any ignore rules it discovered.
                inventory = ProjectFiles{};
                inventory.root_ = root;
                rules = std::make_shared<ProjectExclusions>(root);
                inventory.exclusions_ = rules;
            }
        }
    }
#endif
    if (!verified) selection.enumerate(*rules, limit, checkpoint ? checkpoint : progress);
    inventory.exclusions = rules->finish_binding();
    auto& sources = inventory.sources;
    std::sort(sources.paths.begin(), sources.paths.end());
    sources.candidate_file_count = static_cast<int>(sources.paths.size());
    if (profile.source_fact_max_files > 0 && sources.candidate_file_count > profile.source_fact_max_files) {
        sources.capped_file_count = sources.candidate_file_count - profile.source_fact_max_files;
        sources.paths.resize(static_cast<std::size_t>(profile.source_fact_max_files));
    }
    for (const auto& path : sources.paths)
        if (is_document(path)) inventory.documents.push_back(path);
    if (!inventory.exclusions.current(root)) throw_source_changed_during_verification("read-project-exclusions");
    if (hashes && !sources.capped_file_count) {
        // A cold reader learned these hints during classification. Rebuild
        // their order from the live selection, never from cached membership.
        // Missing entries (including eviction) cannot supply a partial proof.
        hashes->reserve(sources.paths.size());
        for (const auto& path : sources.paths) {
            const auto hint = formats.find((root / path).generic_string());
            if (hint == formats.end() || !hint->second.text) {
                hashes->clear();
                break;
            }
            hashes->push_back(hint->second.hash);
        }
    }
    return inventory;
}
} // namespace shin::context
