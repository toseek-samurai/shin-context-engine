#include "shin/observer/local_query.h"
#include "project_files.h"
#include "local_sessions.h"
#include "shin/observer/local_changes.h"
#include "context_internal.h"
#include "generated_io.h"
#include "generated_snapshot.h"
#include "generation_admission.h"
#include "snapshot_verification.h"
#include "local_source_relevance.h"
#include "source_discovery.h"
#include "source_read.h"
#include "source_relations.h"
#include "local_context_delivery.h"
#include "local_edit_index.h"
#include "local_graph_map.h"
#include "local_read_pair.h"
#include <atomic>
#include <mutex>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif
#ifdef __APPLE__
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace shin::observer {
namespace {
namespace core = shin::context;
constexpr std::uintmax_t selected_bytes_limit = 16U * 1024U * 1024U;
constexpr std::size_t selected_files_limit = 64;

using SourceBindings = std::map<std::string, const Json*>;

// Only explicit diagnostic probes time the individual final checks. These
// intervals stay in the response, outside retained activity and history.
struct VerificationTiming {
    core::SteadyClock::time_point last;
    Json stages, cpu_stages;
    std::optional<std::chrono::nanoseconds> last_cpu;

    static std::optional<std::chrono::nanoseconds> thread_cpu() {
#if defined(_WIN32)
        FILETIME created{}, exited{}, kernel{}, user{};
        if (GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
            const auto ticks = [](FILETIME t) {
                return (static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
            };
            return std::chrono::nanoseconds((ticks(kernel) + ticks(user)) * 100);
        }
#elif defined(CLOCK_THREAD_CPUTIME_ID)
        timespec value{};
        if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) == 0)
            return std::chrono::seconds(value.tv_sec) + std::chrono::nanoseconds(value.tv_nsec);
#endif
        return {};
    }

    VerificationTiming(core::SteadyClock::time_point start, bool diagnostic)
        : last(start), last_cpu(diagnostic ? thread_cpu() : std::nullopt) {}

    void mark(const char* stage) {
        const auto now = core::SteadyClock::now();
        if (last_cpu) {
            const auto cpu = thread_cpu();
            if (cpu && *cpu >= *last_cpu) {
                cpu_stages[stage] = std::chrono::duration<double, std::milli>(*cpu - *last_cpu).count();
                last_cpu = cpu;
            } else last_cpu.reset();
        }
        stages[stage] = std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
    }
};

Json notification_wait_ms(const LocalChanges::FlushTiming& t) {
    Json result{{"total", t.total_ms}};
#ifdef __APPLE__
    result["serialization"] = t.serialized_ms;
    result["native"] = t.native_ms;
    result["callbacks"] = t.callbacks_ms;
    if (t.delivery == LocalChanges::Membership::pending || t.delivery == LocalChanges::Membership::timed_out) {
        result["bounded_wait"] = t.bounded_wait_ms;
        result["inventory"] = t.inventory_ms;
    }
#endif
    return result;
}

#ifdef __APPLE__
// A completed FSEvents flush can precede the notification for a file
// just created by another process. A directory stamp is only a veto:
// an observed change requires a complete comparison with the qualified
// inventory. An ignored file can change a stamp without changing membership.
struct DirectoryStamp {
    dev_t device;
    ino_t inode;
    timespec modification, change;
    bool operator==(const DirectoryStamp& other) const {
        return device == other.device && inode == other.inode &&
               modification.tv_sec == other.modification.tv_sec &&
               modification.tv_nsec == other.modification.tv_nsec &&
               change.tv_sec == other.change.tv_sec && change.tv_nsec == other.change.tv_nsec;
    }
};

using DirectoryStamps = std::vector<DirectoryStamp>;

bool observe_directories(const fs::path& root, const std::vector<std::string>& dirs,
                         const DirectoryStamps* expected, DirectoryStamps* capture) {
    struct Root {
        int fd;
        ~Root() { if (fd >= 0) ::close(fd); }
    } base{::open(root.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW)};
    if (base.fd < 0 || (expected && expected->size() != dirs.size() + 1)) return false;
    if (capture) capture->reserve(dirs.size() + 1);
    for (std::size_t i = 0; i <= dirs.size(); ++i) {
        struct stat st{};
        if ((i ? ::fstatat(base.fd, dirs[i - 1].c_str(), &st, AT_SYMLINK_NOFOLLOW)
               : ::fstat(base.fd, &st)) != 0 || !S_ISDIR(st.st_mode)) return false;
        const DirectoryStamp stamp{st.st_dev, st.st_ino, st.st_mtimespec, st.st_ctimespec};
        if (expected && (*expected)[i] != stamp) return false;
        if (capture) capture->push_back(stamp);
    }
    return true;
}
#endif

// A partial read uses the publisher's observation of the changed tree,
// never the qualification of the old snapshot held by the reader.
struct ReadWindow {
    bool selected_only = false;
    std::optional<std::uint64_t> epoch;
    std::string_view selection_inventory;
    const std::function<void()>& edit_progress;
    bool complete_proof = false;
};

void collect_paths(const Json& value, const SourceBindings& sources, std::set<std::string>& selected) {
    if (value.is_array()) {
        for (const auto& entry : value) collect_paths(entry, sources, selected);
    } else if (value.is_object()) {
        for (const auto& [key, entry] : value.items()) {
            if ((key == "path" || key == "source_path" || key == "target_path" || key == "via" ||
                 key == "declared_in" || key == "older" || key == "newer") && entry.is_string() &&
                sources.contains(entry.get_ref<const std::string&>())) selected.insert(entry.get<std::string>());
            else if (entry.is_structured()) collect_paths(entry, sources, selected);
        }
    }
}
}

struct LocalQuerySession::Impl {
    Config config;
    fs::path workspace, cache;
    core::RuntimeOptions options;
    Json status;
    bool partial = false;
    std::function<void()> verify_authority;
    // The callback must stop before its journal or options are destroyed.
    LocalEditIndex edits;
    std::unique_ptr<LocalChanges> changes;
    std::shared_ptr<const core::GeneratedSnapshot> snapshot;
    std::shared_ptr<core::ProjectFileClassifications> classifications;
    std::unique_ptr<core::SourceDiscoveryIndex> discovery;
    bool selection_trimmed = false;
    std::set<std::string> publication_paths;
    std::vector<std::pair<fs::path, core::FileMetadata>> artifacts;
    std::map<fs::path, core::FileMetadata> cache_files;
    // Rows belong to the immutable snapshot, which outlives this lookup table.
    SourceBindings sources;
    std::map<std::string, bool> links;
    core::ProjectIgnoreBinding exclusions;
    std::map<std::string, std::string> ignore_file_digests;
    std::uint64_t epoch = 0;
#ifdef __APPLE__
    std::string qualified_inventory;
    DirectoryStamps directories;
#endif
    double prepared_ms = 0;
    // The observation stream and SQLite cursor are mutable. Neither
    // lock spans retrieval and verification, nor can they be nested.
    std::mutex observation_mutex, discovery_mutex;
    std::atomic<std::uint64_t> requests{0};
    std::int64_t prepared_at_ms = 0;

    Impl(const Config& input, fs::path project_workspace, fs::path cache_directory, Json ready,
         std::function<void()> authority, const core::Profile* approved_profile, LocalReaderQualification qualification)
        : config(input), workspace(std::move(project_workspace)), cache(std::move(cache_directory)),
          status(std::move(ready)), verify_authority(std::move(authority)) {
        const auto started = core::SteadyClock::now();
        const auto stage = [&](const char* name) noexcept {
            try { if (qualification.progress) qualification.progress(name); } catch (...) { return; }
        };
        options.root = config.root;
        options.out_root = config.out_dir;
        options.profile_dir = config.profile_dir;
        partial = approved_profile != nullptr;
        options.profile = partial ? *approved_profile : core::make_profile(config.profile, config.profile_dir);
        stage("reader-watch");
        changes = std::make_unique<LocalChanges>(std::vector<fs::path>{config.root},
            [this](const fs::path& path, bool directory) { return local_source_relevant(options, path, directory); },
            std::function<void()>{}, std::vector<fs::path>{}, LocalChanges::Start::required,
            [this](const fs::path& path, bool directory) {
                if (options.profile.automatic_project_files && options.profile.bootstrap_only)
                    edits.note(path.lexically_relative(options.root), directory);
            });
        establish_observation(qualification);
        stage("reader-snapshot");
        const core::SnapshotLoadLimits limits{config.max_snapshot_bytes, config.max_file_bytes};
        snapshot = qualification.snapshot ? std::move(qualification.snapshot) : core::GeneratedSnapshot::load(options, limits);
        options.generated_snapshot = snapshot;
        if (options.profile.automatic_project_files) {
            exclusions = core::published_project_exclusions(options.profile, snapshot->manifest());
            ignore_file_digests = verified_ignore_files();
            const auto& files = snapshot->manifest().at("project_files");
            for (const auto& [key, value] : files.items())
                if (key != "git_ignore_directories") status["project_files"][key] = value;
        }
        status["source_scope"] = core::source_discovery_scope(options.profile);
        stage("reader-bindings");
        for (const auto* key : {"sources", "source_fact_sources"}) {
            for (const auto& row : snapshot->manifest().at(key)) {
                if (row.value("content_hash", "").empty()) continue;
                const auto name = row.at("path").get<std::string>();
                if (sources.contains(name) && sources.at(name)->at("content_hash") != row.at("content_hash"))
                    throw Error("local-source-binding-invalid", "Published source bindings disagree.");
                sources[name] = &row;
            }
        }
        const auto paths = core::expected_generated_relative_files(options);
        publication_paths.insert(paths.begin(), paths.end());
        core::verify_snapshot_filesystem(config.out_dir, publication_paths);
        artifacts.reserve(publication_paths.size());
        for (const auto& path : publication_paths) {
            const auto file = config.out_dir / path;
            artifacts.emplace_back(file, core::file_metadata(file));
        }
        // Link existence is an additional generation input, including targets
        // outside the project. Its bounded published inventory is not a scan.
        if (!partial && qualification.prepare_source_discovery) {
            // Build the reader's graph in the same pass that checks document
            // targets. Incoming queries and inspect share this snapshot.
            const auto graph = core::reader_source_graph(options);
            for (const auto& row : graph->links) {
                if ((row.kind == "markdown-link" || row.kind == "path-reference") &&
                    (row.status == "ok" || row.status == "broken"))
                    links.emplace(row.resolved_path, row.status == "ok");
            }
        } else {
            // A document-only session must not retain the entire source graph.
            core::GeneratedInput input_links(options, config.out_dir / core::kGeneratedDir / "links.jsonl");
            for (std::string line; std::getline(input_links, line);) {
                const auto row = core::parse_link_row(line);
                if ((row.kind == "markdown-link" || row.kind == "path-reference") &&
                    (row.status == "ok" || row.status == "broken"))
                    links.emplace(row.resolved_path, row.status == "ok");
            }
        }
        if (!partial && qualification.prepare_source_discovery) {
            stage("reader-source-cache");
            discovery = std::make_unique<core::SourceDiscoveryIndex>(options, cache, qualification.admission.get(),
                std::function<bool()>{}, qualification.preloaded_cache, qualification.committed_seal);
#ifdef __APPLE__
            if (!qualified_inventory.empty() &&
                !observe_directories(config.root, exclusions.directories, nullptr, &directories))
                throw Error("project-updating", "The project directory set changed during reader preparation.");
#endif
        } else if (!partial) {
            // Only the single-use session worker owns this admission beyond
            // setup. Neither the resident reader nor the snapshot retains it.
            options.generation_admission = std::move(qualification.admission);
        }
        if (qualification.prepare_source_discovery && fs::exists(cache)) {
            std::size_t entries = 0;
            for (const auto& entry : fs::directory_iterator(cache)) {
                if (++entries > 32) throw Error("resident-cache-budget", "Private search cache inventory exceeds its bound.");
                if (entry.path().extension() == ".sqlite") cache_files.emplace(entry.path(), core::file_metadata(entry.path()));
            }
        }
        stage("reader-final-verification");
        guard_prepared();
        prepared_ms = core::elapsed_ms_since(started);
        prepared_at_ms = now_ms();
    }

    std::map<std::string, std::string> verified_ignore_files() const {
        std::map<std::string, std::string> files;
        if (!exclusions.current(config.root, [&](const std::string& path, const std::string& bytes) {
            files.emplace(path, digest(bytes));
        })) throw Error("project-updating", "Project exclusions changed; preparing a fresh generation.");
        return files;
    }

    // Synchronous, on the owner of this inventory walk. The final guard
    // would reject a different epoch even if every returned file matched.
    auto inventory_checkpoint(std::uint64_t before, const std::function<void()>& progress) const {
        return [this, before, &progress] {
            if (!changes->healthy() || changes->sequence() != before)
                core::throw_source_changed_during_verification("verify-source-metadata");
            if (progress) progress();
        };
    }

    void establish_observation([[maybe_unused]] const LocalReaderQualification& qualification) {
#ifdef __APPLE__
        if (!partial && qualification.prepare_source_discovery && qualification.admission &&
            options.profile.automatic_project_files && options.profile.bootstrap_only &&
            config.profile == "generic-source" && status.value("readiness_scope", "") == "automatic-project-files")
            qualified_inventory = qualification.admission->source_metadata_digest(digest);
        if (!qualified_inventory.empty()) {
            const bool quiet = changes->flush_for_query();
            epoch = changes->sequence();
            // This subscription has no earlier baseline. A delayed flush
            // requires an independent comparison with the opening audit.
            if (!quiet && !inventory_matches(epoch, qualified_inventory, {}))
                throw Error("project-updating", "Sources changed while starting the reader.");
            return;
        }
#endif
        changes->flush();
        if (!changes->healthy()) throw Error("local-watcher-unavailable", "Reactive source observation could not start.");
        epoch = changes->sequence();
    }

#ifdef __APPLE__
    bool inventory_matches(std::uint64_t before, std::string_view expected,
                           const std::function<void()>& progress) const {
        try {
            const auto observed = core::observe_interactive_worktree_metadata(
                options, inventory_checkpoint(before, progress), classifications.get());
            return !observed.payload.empty() && digest(observed.payload) == expected &&
                   changes->healthy() && changes->sequence() == before;
        } catch (const core::CliError&) {
            return false;
        }
    }
#endif

    // Startup and handoff use separate observations under a publication
    // lock. A late drain cannot authorize either one, or the first query.
    void guard_prepared() {
        ReadWindow current{false, {}, {}, {}};
        guard(&current);
    }

    bool confirm_delivery(ReadWindow* read, LocalChanges::FlushTiming* wait,
                          [[maybe_unused]] const std::function<void()>& progress = {}) {
#ifdef __APPLE__
        if (read && !qualified_inventory.empty() && (!read->selected_only || !read->selection_inventory.empty())) {
            const auto start = wait ? core::SteadyClock::now() : core::SteadyClock::time_point{};
            const bool quiet = changes->flush_for_query(wait);
            // A full request and a closing selection already have a fixed
            // epoch. Only a new selection may open on a later one.
            const auto before = changes->sequence();
            if (!changes->healthy() || ((!read->selected_only || read->epoch) &&
                before != read->epoch.value_or(epoch))) return false;
            const bool changed = !read->selected_only &&
                !observe_directories(config.root, exclusions.directories, &directories, nullptr);
            if (quiet && !changed) return true;

            // A timeout or an earlier drain in flight grants nothing.
            // Re-enumerate every eligible path, document
            // role, exclusion and file stamp under the publication lock.
            if (read->selected_only && !read->epoch) read->epoch = before;
            const auto checking = wait ? core::SteadyClock::now() : core::SteadyClock::time_point{};
            DirectoryStamps candidate;
            if (changed && !observe_directories(config.root, exclusions.directories, nullptr, &candidate)) return false;
            // Even our own late flush may predate an edit to an
            // unselected file. Finish both membership and stamp checks.
            const auto expected = read->selected_only ? read->selection_inventory : std::string_view(qualified_inventory);
            if (!inventory_matches(before, expected, progress)) return false;
            if (!read->selected_only &&
                !observe_directories(config.root, exclusions.directories, changed ? &candidate : &directories, nullptr))
                return false;
            if (wait) {
                wait->inventory_ms = core::elapsed_ms_since(checking);
                wait->total_ms = core::elapsed_ms_since(start);
            }
            if (!changes->healthy() || changes->sequence() != before) return false;
            verify_authority();
            if (!exclusions.revision.empty() && verified_ignore_files() != ignore_file_digests) return false;
            if (changed) directories = std::move(candidate);
            return true;
        }
#else
        (void)read;
#endif
        changes->flush(wait);
        return true;
    }

    // Only a fresh attempt can use a later notification epoch. The caller
    // must discard the entire selection, including provisional text.
    void check_interruption(const ReadWindow& read) const {
        if (read.selected_only && read.complete_proof && read.epoch &&
            changes->healthy() && changes->sequence() != *read.epoch)
            throw Error("selection-interrupted", "Notification arrived during source selection.");
    }

    bool guard(ReadWindow* read = nullptr, VerificationTiming* timing = nullptr,
               bool defer_on_edit = false, LocalChanges::FlushTiming* wait = nullptr,
               Json* intervals = nullptr, bool shared_opening = false) {
        const auto started = core::SteadyClock::now();
        std::lock_guard lock(observation_mutex);
        if (intervals)
            (*intervals)["observation"] = intervals->value("observation", 0.) + core::elapsed_ms_since(started);
        // An unchanged-source selection owns one request-local epoch. Open
        // it before checking authority, never advance it on the closing
        // guard, and never replace the qualified epoch of this reader.
        const bool opening = read && read->selected_only && !read->epoch;
        if (opening) {
            // A delayed event can force a full walk before the edit lookup.
            // Share its single scheduling checkpoint with the edit audit.
            // A yield unwinds this request. Closing fences never yield.
            if (!confirm_delivery(read, wait, read->edit_progress)) {
                check_interruption(*read);
                throw Error("project-updating", "Cannot establish a stable source selection.");
            }
            if (!read->epoch) read->epoch = changes->sequence();
        }
        verify_authority();
        if (timing) timing->mark("authority");
        if (!shared_opening && !exclusions.revision.empty() && verified_ignore_files() != ignore_file_digests)
            throw Error("project-updating", "Project exclusions changed; preparing a fresh generation.");
        if (timing) timing->mark("exclusions");
        const bool confirmed = opening || shared_opening || confirm_delivery(read, wait);
        if (!changes->healthy())
            throw Error("project-updating", "Source observation changed; background preparation is in progress.");
        const auto expected = read && read->epoch ? *read->epoch : epoch;
        if (!confirmed || (!partial && changes->sequence() != expected)) {
            if (defer_on_edit) return false;
            if (read) check_interruption(*read);
            throw Error("project-updating", "Source observation changed; background preparation is in progress.");
        }
        if (timing) timing->mark("notifications");
        // Only the expected names come from the immutable manifest. Recheck
        // the actual directory inventory and every stamp on both passes.
        core::verify_snapshot_filesystem(config.out_dir, publication_paths);
        for (const auto& [path, metadata] : artifacts)
            if (core::file_metadata(path) != metadata)
                throw Error("project-updating", "Published generation changed; background preparation is in progress.");
        for (const auto& [path, metadata] : cache_files)
            if (core::file_metadata(path) != metadata)
                throw Error("project-updating", "Derived search cache changed; background preparation is in progress.");
        if (timing) timing->mark("artifacts");
        for (const auto& [path, exists] : links)
            if (!partial && core::observed_link_exists(options.profile.automatic_project_files, config.root, path) != exists)
                throw Error("project-updating", "A generation dependency changed; background preparation is in progress.");
        if (timing) timing->mark("links");
        return true;
    }

};

LocalQuerySession::LocalQuerySession(const Config& config, const fs::path& workspace, const fs::path& cache, const Json& status,
                                   std::function<void()> authority, const core::Profile* approved_profile,
                                   LocalReaderQualification qualification)
    : impl_(std::make_unique<Impl>(config, workspace, cache, status, std::move(authority), approved_profile, qualification)) {}
LocalQuerySession::~LocalQuerySession() = default;

void LocalQuerySession::take_classifications() {
#ifdef __APPLE__
    if (!impl_->qualified_inventory.empty())
        impl_->classifications = core::take_project_classifications(impl_->config.root);
#endif
}

bool LocalQuerySession::observed_unchanged() {
    if (impl_->partial) {
        try { impl_->guard(); return true; } catch (const std::exception&) { return false; }
    }
#ifdef __APPLE__
    if (!impl_->qualified_inventory.empty()) {
        try {
            auto publication = shin::generated_io::IndexLock::try_read(impl_->config.out_dir);
            if (!publication) return false;
            impl_->guard_prepared();
            return true;
        } catch (const std::exception&) { return false; }
    }
#endif
    impl_->changes->flush();
    return impl_->changes->healthy() && impl_->changes->sequence() == impl_->epoch;
}

bool LocalQuerySession::idle_change_pending() {
#ifdef __APPLE__
    // FSEvents delivers on its own queue. An idle tick can consume the
    // notification token without synchronously draining the system daemon.
    // Request admission and final verification still flush the stream.
    if (!impl_->partial)
        return !impl_->changes->healthy() || impl_->changes->sequence() != impl_->epoch;
#endif
    return !observed_unchanged();
}

void LocalQuerySession::release_for_selection() noexcept {
    std::lock_guard lock(impl_->discovery_mutex);
    if (!impl_->discovery || impl_->selection_trimmed) return;
    impl_->selection_trimmed = true;
    impl_->discovery->release_cached_pages();
}

bool LocalQuerySession::can_retain_sources() const {
    return !impl_->partial && impl_->discovery && impl_->changes->healthy() &&
        impl_->options.profile.automatic_project_files && impl_->options.profile.bootstrap_only &&
        impl_->config.profile == "generic-source" &&
        impl_->status.value("readiness_scope", "") == "automatic-project-files";
}

Json LocalQuerySession::description() const {
    Json result = {{"snapshot_id", impl_->snapshot->id()}, {"payload_bytes", impl_->snapshot->payload_bytes()},
        {"preparation_ms", impl_->prepared_ms}, {"prepared_at_ms", impl_->prepared_at_ms}, {"observation_epoch", impl_->epoch}};
    if (const auto bytes = impl_->snapshot->cloned_bytes()) result["snapshot_cloned_bytes"] = bytes;
    if (impl_->status.contains("source_coverage")) result["source_coverage"] = impl_->status.at("source_coverage");
    if (impl_->status.contains("readiness"))
        result["documentation_warnings"] = impl_->status.at("readiness").value("documentation_warnings", 0);
    result["source_scope"] = impl_->status.at("source_scope");
    if (can_retain_sources()) result["refresh_selection"] = true;
    if (impl_->discovery) {
        const auto cache = impl_->discovery->preparation_metrics();
        if (cache.value("cache_preloaded", false)) result["source_cache_preloaded"] = true;
        if (cache.value("cache_cloned", false)) result["source_cache_cloned"] = true;
        if (cache.at("cache_status") == "restored") {
            result["cache_restore_ms"] = {{"image", cache.at("restore_image_ms")},
                {"integrity", cache.at("restore_integrity_ms")}, {"records", cache.at("restore_records_ms")},
                {"freshness", cache.at("freshness_ms")}, {"terms", cache.at("terminology_ms")}};
        }
    }
    if (impl_->partial) {
        result["retained_profile"] = true;
        result["profile_revision"] = impl_->status.at("profile_revision");
    }
    return result;
}

Json LocalQuerySession::execute(const LocalProjectRequest& request, ReadMode mode, std::string_view selection_inventory,
                                 std::string_view selection_edits, const std::function<void()>& edit_progress,
                                 Json* reader_intervals, LocalReadLane* lane) {
    auto& state = *impl_;
    const bool selected_only = mode == ReadMode::selected_only || mode == ReadMode::published_first;
    if (request.root != state.config.root) throw Error("service-project-denied", "Resident project binding differs.");
    if (selected_only && (!can_retain_sources() || (request.command != "query" &&
        !(request.command == "read" && !request.path.empty() && request.record.empty()))))
        throw Error("project-updating", "A qualified reader is required for this operation.");
    if (request.command == "checkpoint" || request.command == "resume") {
        state.guard();
        auto result = state.status;
        result.erase("readiness"); result["readiness_assessed"] = false;
        result.update(local_session_operation(state.options,state.workspace,request,[&] { state.guard(); }));
        result["command"] = request.command;
        result["freshness_contract"] = {{"mode","explicit-session-worktree-assessment"},{"whole_project_checked_during_request",true}};
        return result;
    }
    const auto started = core::SteadyClock::now();
    const auto generations = core::generation_execution_count();
    const bool joining = lane && lane->pin;
    if (lane && (mode != ReadMode::notify_on_edit || (request.command != "query" && request.command != "read") ||
                 lane->owner != this || joining != (lane->delivery_order != nullptr)))
        throw Error("resident-frame-invalid", "Invalid shared generation operation.");
    auto publication = joining ? nullptr : selected_only ? shin::generated_io::IndexLock::try_read(state.config.out_dir) :
                                                          core::lock_index_for_read(state.config.out_dir);
    if (reader_intervals && !joining) (*reader_intervals)["index_lock"] = core::elapsed_ms_since(started);
    if (!joining && !publication)
        throw Error("selection-publication-busy", "The publication lock is busy. No selection was attempted.");
    // The published epoch is never advanced. Fence a single selection with
    // a fresh watch token while keeping all authority and artifact checks.
    ReadWindow window{selected_only, {}, selection_inventory, edit_progress,
                      selection_edits.starts_with(LocalEditIndex::content_tag)};
    // A status probe occupies the same worker as a search. On macOS a
    // synchronous event drain can outlast the whole admission queue. Use
    // the same bounded drain and verified inventory fallback at both fences.
    LocalChanges::FlushTiming admission_wait, final_wait;
    if (!state.guard(&window, nullptr, mode == ReadMode::notify_on_edit && can_retain_sources(),
                     request.diagnostic || reader_intervals ? &admission_wait : nullptr, reader_intervals, joining))
        return nullptr;
    // The opening inventory applies to both already validated requests.
    // Each member still checks authority, watch epoch and artifacts on
    // entry, and runs a complete independent guard before delivery.
    LocalReadLane::Pin pin;
    const auto start_peer = [&] {
        if (lane && lane->admit_peer) {
            pin = std::move(publication);
            lane->admit_peer(pin);
        }
    };
    if (request.command == "read") start_peer();
    const auto report_delivery = [&] {
        if (!reader_intervals) return;
        (*reader_intervals)["notifications"] = admission_wait.total_ms + final_wait.total_ms;
#ifdef __APPLE__
        // Included in notifications. A slow fallback must not look like
        // time spent waiting for native callbacks or the SQLite cursor.
        (*reader_intervals)["inventory"] = admission_wait.inventory_ms + final_wait.inventory_ms;
#endif
    };
    report_delivery();
    const double admission_ms = core::elapsed_ms_since(started);
    auto result = state.status;
    result["command"] = request.command;
    result["snapshot_id"] = state.snapshot->id();
    result["synchronization"] = "reactive-background";
    result["freshness_contract"] = {{"mode", "background-qualified-published-generation"},
        {"whole_project_checked_during_request", false}, {"selected_sources_verified", true},
        {"observation_epoch", state.epoch}, {"prepared_at_ms", state.prepared_at_ms}};
    // Qualification is historical evidence, not a fresh audit result.
    result["background_readiness"] = std::move(result.at("readiness"));
    result.erase("readiness");
    result["readiness_assessed"] = false;
    if (selected_only) {
        result.erase("background_readiness");
        result.erase("watch");
        result.erase("project_files");
        result["state"] = "refreshing";
        result["verified_source_selection"] = true;
        result["query_scope"] = "verified-unchanged-sources";
        result["local_ready"] = false;
        result["retrieval_ready"] = true;
        result["next_action"] = "use-verified-sources-only";
        result["freshness_contract"]["mode"] = "refresh-selected-sources";
        result["freshness_contract"]["observation_epoch"] = *window.epoch;
        result["source_coverage"] = {{"state", "partial"}, {"reason", "project-updating"},
            {"notice", "Indexing changes. Only verified unchanged source text is included. New or changed files, document conclusions and relationships may be missing. Do not infer absence."}};
    } else if (!state.partial && request.command != "status" && !request.diagnostic) {
        // The watch journal describes scheduler activity. Do not read it on
        // the evidence path or forward a stale copy from reader preparation.
        // Both live guards and the final source checks still run.
        result.erase("watch");
    } else if (fs::exists(state.workspace / "watch")) {
        result["watch"] = local_watch_status(state.workspace / "watch");
    }
    const auto retrieval_started = core::SteadyClock::now();
    core::RetrievalSession session(state.snapshot, false);
    Json source;
    std::set<std::string> paths;
    std::set<std::string> omitted;
    const auto verified_file = [&](const std::string& path) {
        const auto found = state.sources.find(path);
        if (found == state.sources.end()) { omitted.insert(path); return false; }
        try {
            (void)core::read_bound_source(state.config.root, path,
                found->second->at("content_hash"), selected_bytes_limit);
            return true;
        } catch (const core::CliError&) { omitted.insert(path); return false; }
    };
    double document_ms = 0, source_ms = 0, collection_ms = 0;
    // A suspended or descheduled reader can have a long wall interval and
    // little thread CPU. Keep this separate from time waiting for a slot.
    const auto cpu_sample = [&] {
        return reader_intervals ? VerificationTiming::thread_cpu() : std::nullopt;
    };
    const auto record_cpu = [&](const char* phase, std::optional<std::chrono::nanoseconds> before) {
        if (!before) return;
        if (const auto after = cpu_sample(); after && *after >= *before)
            (*reader_intervals)["thread_cpu_ms"][phase] =
                std::chrono::duration<double, std::milli>(*after - *before).count();
    };
    const LocalEditIndex::Observation observation{state.snapshot->id(), selection_inventory,
        selection_edits, window.epoch.value_or(0)};
    std::optional<LocalEditIndex::Selection> edit;
    const bool edit_read = request.command == "read" && LocalEditIndex::token(request.snapshot);
    if (selected_only && !selection_edits.empty() && (request.command == "query" || edit_read)) {
        const auto before = core::SteadyClock::now();
        try {
            edit = state.edits.select(request, state.config, state.sources, observation);
        } catch (const core::CliError& error) {
            if (error.code() == "source-read-invalid-range") throw;
            return nullptr;
        } catch (const fs::filesystem_error&) { return nullptr; }
        if (edit) {
            // An edited match still needs a full independent membership
            // audit. Yield before that work if peers are waiting. No bytes
            // or approval from this probe survive the next admission.
            if (mode == ReadMode::published_first)
                throw Error("selection-deferred", "Edited file verification is pending.");
            source_ms = collection_ms = core::elapsed_ms_since(before);
            source = std::move(edit->source);
            paths.insert(edit->path);
            result["query_scope"] = "verified-edited-source";
            result["freshness_contract"]["mode"] = "refresh-edited-source";
            result["source_coverage"]["notice"] =
                "Verified text of one edited file only. Its temporary snapshot supports reads of that file. "
                "Project-wide matches, dependencies and usage are not confirmed. Query again after publication.";
            if (!edit_read)
                result["document_context"] = {{"evidence", Json::array()}, {"answer_complete", false},
                    {"query_coverage", {{"state", "partial"}, {"scope", "edited-declaration"}}}};
        }
    }
    if (edit_read && !edit)
        throw Error("source-snapshot-mismatch", "The edited file view has expired. Query the project again.");
    if (!edit && request.command == "query") {
        if (!selected_only && core::trim(request.query).empty())
            core::throw_usage_error("missing-query", "A non-empty query is required.");
        if (!state.partial) {
            const auto source_started = core::SteadyClock::now();
            const auto source_cpu = cpu_sample();
            if (!state.discovery) throw Error("service-method-denied", "Session preparation does not admit source queries.");
            {
                std::lock_guard lock(state.discovery_mutex);
                if (reader_intervals) (*reader_intervals)["source_index"] = core::elapsed_ms_since(source_started);
                // The first query owns the cursor before the second can
                // contend for it. It can overlap the first result's checks.
                start_peer();
                source = selected_only ? state.discovery->selected_context_at_snapshot(state.options, request.query) :
                    state.discovery->context_at_snapshot(state.options, request.query);
            }
            record_cpu("source", source_cpu);
            if (selected_only && source.at("context").at("bodies").empty()) return nullptr;
            if (selected_only && source.contains("changed_candidates_omitted")) {
                auto& coverage = result.at("source_coverage");
                coverage["changed_candidates_omitted"] = source.at("changed_candidates_omitted");
                coverage["notice"] = "Indexing changes. Some additional matches changed since publication and "
                    "were omitted. Only the returned text is verified. Do not infer absence or complete coverage.";
            }
            collection_ms = source.at("collection_ms").get<double>();
            source_ms = core::elapsed_ms_since(source_started);
        }
        if (selected_only) {
            result["document_context"] = {{"evidence", Json::array()}, {"answer_complete", false},
                {"query_coverage", {{"state", "partial"}, {"scope", "source-only-during-refresh"}}}};
        } else if (!source.is_null() &&
                   source.at("context").value("relation_scope", "") == "observed-static-call-path") {
            result["document_context"] = {{"evidence", Json::array()}, {"answer_complete", false},
                {"query_coverage", {{"scope", "verified-call-path"}}}};
        } else {
            const auto document_started = core::SteadyClock::now();
            const auto document_cpu = cpu_sample();
            const auto query = core::make_command_query_request(state.options.profile, {"--", request.query}, 4, 2);
            result["document_context"] = session.brief(query, core::BriefProjection::compact);
            document_ms = core::elapsed_ms_since(document_started);
            record_cpu("documents", document_cpu);
        }
        if (state.partial) {
            const auto source_started = core::SteadyClock::now();
            auto& evidence = result["document_context"]["evidence"];
            Json retained = Json::array();
            for (const auto& row : evidence) {
                std::set<std::string> selected;
                collect_paths(row, state.sources, selected);
                bool safe = !selected.empty();
                for (const auto& path : selected) if (!verified_file(path)) safe = false;
                for (const auto& relation : state.snapshot->manifest().value("document_lifecycle", Json::object())
                        .value("relations", Json::array())) {
                    if (relation.value("older", "") == row.value("path", "") &&
                        (!verified_file(relation.at("declared_in")) || !verified_file(relation.at("newer")))) safe = false;
                }
                if (safe) retained.push_back(row);
            }
            evidence = std::move(retained);
            auto& document = result["document_context"];
            // These projections describe the unfiltered historical selection.
            // Omit them rather than claiming coverage or ranks for excluded files.
            for (const auto* key : {"ranked_paths", "verification_paths", "query_coverage", "identifier_scope", "document_lifecycle"})
                document.erase(key);
            document["evidence_budget"]["returned_records"] = evidence.size();
            document["query_coverage"] = {{"state", "partial"}, {"scope", "verified-retained-evidence"}};
            source_ms = core::elapsed_ms_since(source_started);
        }
        collect_paths(result.at("document_context"), state.sources, paths);
        collect_paths(source, state.sources, paths);
    } else if (!edit && (request.command == "inspect" || request.command == "read")) {
        if (request.snapshot != state.snapshot->id())
            throw Error("source-snapshot-mismatch", "Follow-up belongs to a different published generation.");
        if (selected_only && !state.sources.contains(request.path)) return nullptr;
        if (state.partial && request.path.empty())
            throw Error("partial-file-path-required", "Partial context reads require an explicit project-relative file path.");
        if (request.source_range.is_array()) {
            for (const auto& item : request.source_range) {
                const auto& path = item.at("path").get_ref<const std::string&>();
                if (selected_only && !state.sources.contains(path)) return nullptr;
                if (state.partial && !verified_file(path)) break;
            }
        }
        if (state.partial && (!omitted.empty() || (!request.source_range.is_array() && !verified_file(request.path)))) {
            source = Json{{"complete", false}, {"records", Json::array()}};
        } else if (request.command == "inspect" && request.path.empty() && graph_map_request(request.inspect_analysis)) {
            if (!request.diagnostic || !state.discovery || state.partial || selected_only)
                throw Error("project-updating", "Project map requires a current qualified generation.");
            source = project_graph_map(state.sources, *core::reader_source_graph(state.options),
                                       state.snapshot->id(), request.inspect_analysis);
        } else if (request.command == "inspect" && request.path.empty()) {
            if (!state.discovery)
                throw Error("service-method-denied", "Contract lookup requires a qualified source reader.");
            std::lock_guard lock(state.discovery_mutex);
            source = state.discovery->contracts_at_snapshot(state.options, request.inspect_analysis);
        } else if (request.command == "inspect")
            source = session.inspect(request.path, request.inspect_symbol, request.inspect_cursor, request.inspect_analysis);
        else {
            const bool file = request.record.empty();
            if (file && !state.snapshot->scanned_sources().find(request.path)) {
                const auto& manifest = state.snapshot->manifest();
                const auto& documents = manifest.at("sources");
                if (std::any_of(documents.begin(), documents.end(), [&](const auto& row) {
                    return row.value("path", "") == request.path;
                })) throw Error("source-read-document-only", "This path is indexed as a document, not a scanned source file. Use document evidence or an authorized local file reader.");
            }
            source = session.read_selected(source_read_selection(request).dump());
        }
        collect_paths(source, state.sources, paths);
    } else if (!edit && request.command != "status") throw Error("service-method-denied", "Resident reader only serves project reads.");
    const double retrieval_ms = core::elapsed_ms_since(retrieval_started);
    if (joining) {
        // Finish in FIFO order. Never hold the SQLite cursor or the
        // observation lock while waiting. The closing checks follow the wait.
        const auto before = core::SteadyClock::now();
        std::lock_guard turn(*lane->delivery_order);
        if (reader_intervals) (*reader_intervals)["reply_order"] = core::elapsed_ms_since(before);
    }
    const auto verification_started = core::SteadyClock::now();
    VerificationTiming verification{verification_started, request.diagnostic};
    auto* timing = request.diagnostic ? &verification : nullptr;
    if (selected_only && (paths.empty() || (request.command == "read" && !paths.contains(request.path))))
        return nullptr;
    // A selection is allowed to serve unchanged neighbours, but cannot
    // answer a request for a particular file by silently losing that file.
    if (selected_only && request.command == "query") {
        const auto file = core::source_query_file_constraint(request.query);
        if (!file.empty() && !paths.contains(file)) {
            if (state.sources.contains(file) || file.find('/') != file.npos) return nullptr;
            const auto suffix = "/" + file;
            if (std::none_of(paths.begin(), paths.end(),
                             [&](const auto& path) { return path.ends_with(suffix); })) return nullptr;
        }
    }
    if (paths.size() > selected_files_limit) throw Error("selected-source-budget", "Selected source verification exceeds its file budget.");
    std::uintmax_t bytes = 0;
    std::map<std::string, core::FileMetadata> observed;
    if (edit) {
        try {
            state.edits.verify(state.options, observation, *edit,
                state.inventory_checkpoint(observation.epoch, edit_progress), state.classifications.get());
        }
        catch (const core::CliError&) { state.check_interruption(window); return nullptr; }
        catch (const fs::filesystem_error&) { return nullptr; }
    }
    const auto content_hash = [&](const std::string& path) -> const std::string& {
        return edit ? edit->hash : state.sources.at(path)->at("content_hash").get_ref<const std::string&>();
    };
    const auto check_started = core::SteadyClock::now();
    core::BoundSourceReader closing_files(state.config.root);
    for (const auto& path : paths) {
        const auto size = edit ? edit->metadata.byte_count : state.sources.at(path)->at("bytes").get<std::uintmax_t>();
        if (size > selected_bytes_limit - bytes) throw Error("selected-source-budget", "Selected source verification exceeds its byte budget.");
        bytes += size;
        const auto before = core::file_metadata(state.config.root / path);
        if (edit && before != edit->metadata) return nullptr;
        (void)closing_files.read(path, content_hash(path), selected_bytes_limit);
        observed.emplace(path, before);
    }
    if (reader_intervals) (*reader_intervals)["source_check"] = core::elapsed_ms_since(check_started);
    if (timing) timing->mark("source_bytes");
    LocalContextDelivery delivery(result, state.config);
    if (request.command == "query" && state.partial)
        result["source_context"] = "Partial approved context: use the verified document evidence and snapshot-bound file reads. New or changed sources are not included.";
    else if (request.command == "query")
        delivery.query(std::move(result.at("document_context")), source, state.status.at("source_scope"));
    else if (request.command == "inspect" && state.partial && !omitted.empty())
        result["source_inventory"] = {{"records", Json::array()}, {"complete", false}};
    else if (request.command == "read" && state.partial && !omitted.empty()) {
        result["source_context"] = "Source omitted: current bytes do not match the approved snapshot.";
        result["native_read_complete"] = false;
    } else if (request.command == "inspect" || request.command == "read") delivery.followup(source, request.source_range);
    if (timing) timing->mark("projection");
    state.guard(&window, timing, false, timing || reader_intervals ? &final_wait : nullptr, reader_intervals);
    report_delivery();
    for (const auto& [path, metadata] : observed)
        if (core::profile_path_contains_symlink(state.config.root, path) || core::file_metadata(state.config.root / path) != metadata)
            core::throw_file_changed_during_verification(state.config.root / path);
    if (timing) timing->mark("source_stability");
    if (state.partial) {
        auto& coverage = result["source_coverage"];
        coverage["omitted_files"] = omitted.size();
        coverage["files"] = Json::array();
        for (const auto& path : omitted) {
            if (coverage["files"].size() >= 8) break;
            coverage["files"].push_back({{"path", path}, {"reason", "source-not-verified"}});
            if (coverage["files"].dump().size() > 4096) { coverage["files"].erase(coverage["files"].size() - 1); break; }
        }
        result["freshness_contract"]["mode"] = "approved-snapshot-selected-source-verification";
    }
    result["answer_complete"] = false;
    result["query_persisted"] = false;
    result["work_performed"] = {{"full_generations", core::generation_execution_count() - generations}, {"resident_hit", true},
        {"selected_files", paths.size()}, {"selected_source_bytes", bytes}, {"request_sequence", ++state.requests}};
    // Journal identities come only from successfully verified sources.
    // Salt the file with this installation and project; unrelated generation
    // changes must not turn unchanged bytes into a new file version.
    const auto journal_file_id = [&](const std::string& path) {
        return digest("shin-read-file-v1:" + request.home.string() + ":" + state.config.root.string() + ":" + path);
    };
    if (request.command == "query" && !request.session_id.empty()) {
        std::set<std::string> returned;
        if (!state.partial) for (const auto& body : source.at("context").at("bodies"))
            returned.insert(journal_file_id(body.at("path").get_ref<const std::string&>()));
        for (const auto& evidence : result.at("document_context").at("evidence")) {
            const auto path = evidence.value("path", std::string{});
            if (paths.contains(path)) returned.insert(journal_file_id(path));
        }
        result["work_performed"]["query_file_ids"] = std::move(returned);
    }
    if (request.command == "read" && !request.path.empty() && paths.size() == 1 && paths.contains(request.path) &&
        result.value("native_read_complete", Json()) == true) {
        const auto file = journal_file_id(request.path);
        result["work_performed"]["read_identity"] = {{"file_id",file},
            {"version_id",digest(file + ":" + content_hash(request.path))}};
    }
    if (timing) {
        timing->mark("accounting");
        result["verification_phases_ms"] = std::move(timing->stages);
        if (timing->last_cpu) result["verification_thread_cpu_ms"] = std::move(timing->cpu_stages);
        result["notification_wait_ms"] = {{"admission", notification_wait_ms(admission_wait)},
                                           {"final", notification_wait_ms(final_wait)}};
#ifdef __APPLE__
        const auto fallback = [&](const char* phase, LocalChanges::Membership delivery) {
            if (delivery == LocalChanges::Membership::pending)
                result["notification_fallback"][phase] = "already-pending";
            else if (delivery == LocalChanges::Membership::timed_out)
                result["notification_fallback"][phase] = "wait-expired";
        };
        fallback("admission", admission_wait.delivery);
        fallback("final", final_wait.delivery);
#endif
    }
    result["phase_ms"] = {{"admission", admission_ms}, {"retrieval", retrieval_ms},
        {"documents", document_ms}, {"source", source_ms}, {"source_collection", collection_ms},
        {"final_verification", core::elapsed_ms_since(verification_started)}};
    delivery.summarize();
    if (selected_only && request.command == "query") {
        auto& summary = result.at("context_result");
        if (summary.at("source_fragments_shown") == 0) return nullptr;
        // A reduced selection is justified by the declaration in body 1.
        // A locator, or the text of a different body, cannot replace it.
        if (source.contains("changed_candidates_omitted") && !delivery.shows_leading_source()) return nullptr;
        summary["availability"] = "refreshing";
        if (edit) summary["source_basis"] = "edited-declaration";
        summary["notice"] = result.at("source_coverage").at("notice");
        summary["next_action"] = "read-verified-source-paths";
    }
    if (result.dump().size() + 1 > 65536) throw Error("output-limit", "Resident response exceeds the bounded local view.");
    return result;
}
}
