#include "project_files.h"
#include "context_internal.h"
#include "execution_io.h"
#include <simdjson/simdjson.h>
#include "project_ignore.h"
#ifdef __APPLE__
#include "project_leaf_macos.h"
#endif

namespace shin::context {
namespace {

bool text_bytes(std::string_view bytes) {
    return simdjson::validate_utf8(bytes.data(), bytes.size()) &&
        std::none_of(bytes.begin(), bytes.end(), [](unsigned char ch) {
            return ch < 0x20 && ch != '\t' && ch != '\n' && ch != '\r' && ch != '\f';
        });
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
    struct Entry { FileMetadata file; bool text; };
    struct Pending { std::string path; FileMetadata metadata; std::string bytes; bool text = false; };
    static constexpr std::size_t batch_bytes = 512 * 1024;
    const fs::path& root;
    ProjectFiles& inventory;
    const ProjectFiles::TextVisitor& visit;
    const std::size_t file_limit;
#ifdef __APPLE__
    // Range lookup uses the existing bounded classification cache. No
    // separate directory listing or negative ignore lookup is retained.
    inline static thread_local std::map<std::string, Entry> formats;
#else
    inline static thread_local std::unordered_map<std::string, Entry> formats;
#endif
    std::vector<Pending> pending;
    std::vector<ProjectFiles::VerifiedText> selected;
    std::size_t bytes = 0;

    void accept(const std::string& path, const FileMetadata& metadata, bool text) {
        if (!text) { ++inventory.omissions.binary_files; return; }
        inventory.sources.paths.push_back(path);
        inventory.sources.text_bytes += metadata.byte_count;
    }
public:
    TextSelection(const fs::path& directory, ProjectFiles& selected,
                  const ProjectFiles::TextVisitor& visitor, std::size_t maximum)
        : root(directory), inventory(selected), visit(visitor), file_limit(maximum) {}

    void add(const fs::path& absolute, const std::string& path, const FileMetadata& metadata) {
        // Repeated membership walks already have the full directory entry.
        // Only a matching stamp may reuse its text/binary classification.
#ifdef _WIN32
        const auto found = formats.find(absolute.generic_string());
#else
        const auto found = formats.find(absolute.native());
#endif
        if (found != formats.end() && found->second.file == metadata && (!visit || !found->second.text)) {
            accept(path, metadata, found->second.text);
            return;
        }
        // Oversized batch members are always read alone under the file limit.
        if (!pending.empty() && metadata.byte_count > batch_bytes - bytes) flush();
        pending.push_back({path, metadata, {}});
        bytes += metadata.byte_count;
        // A cold inventory needs the same bounded reads as a text visitor.
        // Cache hits still avoid I/O and the final selection is sorted before
        // applying the file cap, independent of which reads were deferred.
        if (pending.size() == 256 || bytes >= batch_bytes) flush();
    }
#ifdef __APPLE__
    // The format cache suggests names only. Accept nothing until all the
    // directory's entries are accounted for, with fresh policy and stamps.
    bool reconcile_leaf(const fs::path& directory, dev_t device, const std::string& relative,
                        const ProjectExclusions& rules, ProjectExclusions::Decision parent, std::size_t limit) {
        const auto prefix = directory.native() + '/';
        const auto first = formats.lower_bound(prefix);
        if (first == formats.end() || !first->first.starts_with(prefix)) return false;
        auto last = first;
        std::size_t count = 0;
        while (last != formats.end() && last->first.starts_with(prefix)) {
            if (last->first.find('/', prefix.size()) != std::string::npos) return false;
            ++count;
            ++last;
        }

        apfs::DirectoryState before{}, after{};
        if (!before.read(directory, device) || before.count != count ||
            ::faccessat(AT_FDCWD, directory.c_str(), R_OK | X_OK, AT_EACCESS) != 0) return false;
        for (auto it = first; it != last; ++it) {
            const auto& [absolute, entry] = *it;
            const auto name = absolute.substr(prefix.size());
            const auto path = relative + '/' + name;
            if (!eligible_entry(name, path, false) || project_path_too_long(path) ||
                rules.decide(path, false, parent).excluded || entry.file.byte_count > limit ||
                !apfs::regular_file_named(absolute, name) ||
                source_file_metadata(absolute, "classify-project-file") != entry.file) return false;
        }
        if (!after.read(directory, device) || std::memcmp(&before, &after, sizeof before) != 0) return false;

        for (auto it = first; it != last; ++it)
            accept(relative + '/' + it->first.substr(prefix.size()), it->second.file, it->second.text);
        return true;
    }
#endif
    void flush() {
        if (pending.empty()) return;
        const SourceReadBatch batch(root);
        const auto workers = std::min(ProjectFiles::max_text_workers, worker_count_for_items(pending.size(), 24));
        parallel_for_indices(pending.size(), [&](std::size_t index) {
            auto& item = pending[index];
            try {
                item.bytes = batch.read(item.path, item.metadata.byte_count);
            } catch (const CliError& error) {
                if (error.code() != "execution-input-too-large") throw;
                throw_source_changed_during_verification("classify-project-file");
            }
            if (source_file_metadata(root / item.path, "classify-project-file") != item.metadata)
                throw_source_changed_during_verification("classify-project-file");
            item.text = text_bytes(item.bytes);
        }, workers);
        for (const auto& item : pending) {
            if (formats.size() >= 65536) formats.clear();
            formats.insert_or_assign((root / item.path).generic_string(), Entry{item.metadata, item.text});
            if (item.text && visit && inventory.sources.paths.size() < file_limit)
                selected.push_back({item.path, item.metadata, item.bytes});
            accept(item.path, item.metadata, item.text);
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

std::string read_project_text(const SourceReadBatch& batch, const std::string& path, std::size_t maximum_bytes) {
    return require_text(batch.read(path, maximum_bytes));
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
                                const std::function<void()>& checkpoint, Scan mode) {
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
    struct Parent {
        ProjectExclusions::Decision decision;
        std::size_t prefix_size;
    };
    std::vector<Parent> parents(1);
    std::string relative;
    const auto limit = static_cast<std::size_t>(profile.source_fact_max_file_bytes);
    const auto file_limit = static_cast<std::size_t>(profile.source_fact_max_files);
    TextSelection selection(root, inventory, visit, file_limit);
#ifdef __APPLE__
    const auto device = mode == Scan::reconciliation && !visit && !checkpoint
        ? apfs::local_device(root) : std::nullopt;
#else
    (void)mode;
#endif
    std::error_code ec;
    fs::recursive_directory_iterator it(root, ec), end;
    if (ec) throw_source_observation_error("enumerate-source-root", ec);
    std::size_t visited = 0;
    while (it != end) {
        if (checkpoint && visited++ % 64 == 0) checkpoint();
        // The iterator already gives us the depth. Reuse the parent's
        // project-relative prefix instead of reparsing both absolute paths.
        parents.resize(static_cast<std::size_t>(it.depth()) + 1);
        relative.resize(parents.back().prefix_size);
        if (!relative.empty()) relative.push_back('/');
        const auto name = it->path().filename().generic_string();
        relative += name;
        const auto status = it->symlink_status(ec);
        if (ec) throw_source_observation_error("enumerate-source-entry", ec);
        const bool directory = fs::is_directory(status);
        // Recursion is only enabled for a validated parent. The iterator
        // appends a single filename, so every component still passes the
        // same path, UTF-8 and control character checks exactly once.
        if (fs::is_symlink(status) || !eligible_entry(name, relative, directory)) {
            it.disable_recursion_pending();
            ++inventory.omissions.excluded_entries;
        } else {
            const auto decision = rules->decide(relative, directory, parents.back().decision);
            if (decision.excluded && !(directory && rules->may_include_below(relative, decision))) {
                it.disable_recursion_pending();
                ++inventory.omissions.excluded_entries;
            } else if (project_path_too_long(relative)) {
                // No descendant can fit. Count a skipped subtree once, before
                // reading any payload or spending a slot in the file budget.
                it.disable_recursion_pending();
                ++inventory.omissions.overlong_paths;
            } else if (directory) {
                if (!decision.git_ignored) rules->enter_directory(relative);
#ifdef __APPLE__
                if (device && selection.reconcile_leaf(it->path(), *device, relative, *rules, decision, limit))
                    it.disable_recursion_pending();
                else
#endif
                    parents.push_back({decision, relative.size()});
            } else if (fs::is_regular_file(status)) {
                const auto metadata = source_file_metadata(it->path(), "classify-project-file");
                if (metadata.byte_count > limit) {
                    ++inventory.omissions.oversized_files;
                } else {
                    selection.add(it->path(), relative, metadata);
                }
            }
        }
        it.increment(ec);
        if (ec) throw_source_observation_error("enumerate-source-entry", ec);
    }
    selection.flush();
    inventory.exclusions = rules->binding();
    if (!inventory.exclusions.current(root)) throw_source_changed_during_verification("read-project-exclusions");
    auto& sources = inventory.sources;
    std::sort(sources.paths.begin(), sources.paths.end());
    sources.candidate_file_count = static_cast<int>(sources.paths.size());
    if (profile.source_fact_max_files > 0 && sources.candidate_file_count > profile.source_fact_max_files) {
        sources.capped_file_count = sources.candidate_file_count - profile.source_fact_max_files;
        sources.paths.resize(static_cast<std::size_t>(profile.source_fact_max_files));
    }
    for (const auto& path : sources.paths)
        if (is_document(path)) inventory.documents.push_back(path);
    return inventory;
}
} // namespace shin::context
