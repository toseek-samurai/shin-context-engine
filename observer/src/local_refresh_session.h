#pragma once
#include "shin/observer/local_changes.h"
#include "shin/observer/observer.h"
#include "generation_admission.h"
#include "generated_io.h"
#include "snapshot_verification.h"
#include "local_source_relevance.h"
#include "local_refresh_resources.h"
#include <atomic>
#include <utility>
#ifdef __APPLE__
#include <array>
#include <pwd.h>
#include <unistd.h>
#endif

namespace shin::observer {
// CPU across all threads in this refresh worker, including joined readers.
// A blocked or descheduled worker still accrues wall time.
struct RefreshCpu {
    double user_ms, system_ms;
    static std::optional<RefreshCpu> sample() noexcept;
    static std::optional<RefreshCpu> since(const std::optional<RefreshCpu>& start) noexcept {
        if (!start) return {};
        const auto end = sample();
        if (!end || end->user_ms < start->user_ms || end->system_ms < start->system_ms) return {};
        return RefreshCpu{end->user_ms - start->user_ms, end->system_ms - start->system_ms};
    }
};

// An automatic refresh may transfer its live observations within one
// invocation and one uninterrupted publication lock. Never serialized.
struct CurrentObservation {
    struct Transfer {
        std::unique_ptr<shin::generated_io::IndexLock> lock;
        std::shared_ptr<const shin::context::GenerationAdmission> admission;
        shin::context::PublicationObservation read;
    };
    std::unique_ptr<Transfer> transfer;
    bool transferred = false;
    // Only the private automatic refresh path can request this joint check.
    std::string stale_profile_hash;
    std::optional<bool> stale_profile_valid;
    // Private proof of the complete bounded edit set. Never journal paths.
    std::string selection_edits;
    std::unique_ptr<shin::generated_io::IndexLock> lock;
    std::optional<shin::context::VerifiedSnapshot> snapshot;
    std::shared_ptr<const shin::context::GeneratedSnapshot> reader;
    std::optional<shin::context::GenerationAdmission::PendingReader> pending_reader;
    std::unique_ptr<shin::context::AuditedWorktree> sources;
    std::unique_ptr<shin::context::CandidateReads> candidate_reads;
    std::function<bool()> membership;
    std::function<bool()> source_event;
};
Json sample_for_qualification(const Config& config, const std::string& root_identity,
                              CurrentObservation& current, const std::function<void(const std::string&)>& progress = {});
Json record_for_qualification(const Config& config, CurrentObservation& current);

// The first drain runs before staging. Only an inconclusive result can
// defer the decision until after discovery and document parsing. The
// provider is local to this generation and is called before any workers.
template<class Probe>
std::function<shin::context::CandidateReads*()> stage_candidate_reads(
        shin::context::CandidateReads& reads, const LocalChanges& source, std::uint64_t epoch, Probe probe) {
    using Membership = LocalChanges::Membership;
    const auto first = probe(LocalChanges::DrainBudget::half);
    if (first != Membership::quiet && first != Membership::pending && first != Membership::timed_out) return {};
    return [&, first, epoch, probe]() -> shin::context::CandidateReads* {
        if (!source.healthy() || source.sequence() != epoch) return nullptr;
        if (first != Membership::quiet && probe(LocalChanges::DrainBudget::half) != Membership::quiet)
            return nullptr;
        return source.healthy() && source.sequence() == epoch ? &reads : nullptr;
    };
}

// Stay within the payload storage for 8192 old map rows, before allocator or
// node overhead. The new accounting includes checkpoint dependencies and reply.
inline constexpr std::size_t kRefreshCheckpointBytes =
    8192 * sizeof(std::pair<const std::string, shin::context::WorktreeSourceState>);

inline std::vector<fs::path> local_refresh_monitor_roots(std::vector<fs::path> roots, bool scoped = false) {
#ifdef __APPLE__
    // Refresh workers inherit only LC_ALL. Resolve the account once, using
    // the same canonical spelling as registered roots. If this fails, keep
    // exact watches instead of guessing a safe parent from the environment.
    static const fs::path home = []() -> fs::path {
        struct passwd account{};
        struct passwd* found = nullptr;
        std::array<char, 16384> buffer{};
        if (::getpwuid_r(::geteuid(), &account, buffer.data(), buffer.size(), &found) ||
            !found || !found->pw_dir || found->pw_dir[0] != '/') return {};
        std::error_code error;
        return fs::canonical(found->pw_dir, error);
    }();
    const auto broad_parent = [&](const fs::path& parent) {
        return parent.empty() || parent == parent.root_path() || parent.parent_path() == parent.root_path() ||
               parent.parent_path() == "/Users" || parent.parent_path() == "/Volumes" ||
               local_path_below(home, parent);
    };
    // When a project and its private service home are siblings, their
    // containing folder can serve all such pairs (including deep trees).
    // Do not turn the user's home or a volume into the shared stream.
    if (!scoped && roots.size() == 3) {
        const auto parent = roots.front().parent_path();
        const auto service_home = roots.back().parent_path().parent_path();
        if (!home.empty() && !broad_parent(parent) && service_home.parent_path() == parent &&
            local_path_below(roots[1], roots.back())) return {parent};
    }
    // One recursive workspace watch also covers the index below it.
    std::sort(roots.begin(), roots.end());
    roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
    std::vector<fs::path> exact;
    for (const auto& root : roots)
        if (std::none_of(exact.begin(), exact.end(), [&](const auto& parent) { return local_path_below(root, parent); }))
            exact.push_back(root);
    if (scoped || home.empty() || exact.size() < 2) return exact;
    // Unrelated trees (for example a mounted source volume and a home
    // workspace) previously had exact watches. Do not expand their scope.
    auto common = exact.front();
    for (const auto& root : exact)
        while (!local_path_below(root, common) && common != common.root_path()) common = common.parent_path();
    if (common == common.root_path()) return exact;
    // WatchRoot pins the ancestors of every stream. Share sibling containers
    // without folding an entire home directory into a single failure domain.
    std::vector<fs::path> streams;
    for (const auto& root : exact) {
        const auto parent = root.parent_path();
        const bool broad = broad_parent(parent) ||
            std::any_of(exact.begin(), exact.end(), [&](const auto& other) {
                return other.parent_path() != parent && local_path_below(other, parent);
            });
        streams.push_back(broad ? root : parent);
    }
    std::sort(streams.begin(), streams.end());
    streams.erase(std::unique(streams.begin(), streams.end()), streams.end());
    return streams;
#else
    (void)scoped;
    return roots;
#endif
}

// Ephemeral process-owned continuation of a full background qualification. It is
// never serialized, accepted from RPC, or used as request/source-read authority.
class LocalRefreshSession {
public:
    struct CheckpointTimings {
        std::optional<LocalChanges::FlushTiming> open, close;
        std::optional<double> verify;
        std::optional<shin::context::IdleGenerationCheckpoint::Verification> checks;
        std::optional<RefreshCpu> cpu;
        void append_to(Json& work, std::size_t room) const {
            if (open) work["metadata_open_ms"] = open->total_ms;
            if (verify) work["metadata_verify_ms"] = *verify;
            if (close) work["metadata_close_ms"] = close->total_ms;
            if (checks && room >= 2048) {
                work["metadata_selection_ms"] = checks->scan.selection_ms;
                work["metadata_stamps_ms"] = checks->scan.stamps_ms;
                work["metadata_links_ms"] = checks->links_ms;
                work["metadata_outputs_ms"] = checks->outputs_ms;
                work["metadata_files"] = checks->scan.files;
                work["metadata_classification_reads"] = checks->scan.reads;
                work["metadata_classification_bytes"] = checks->scan.read_bytes;
                if (cpu) {
                    work["metadata_user_ms"] = cpu->user_ms;
                    work["metadata_system_ms"] = cpu->system_ms;
                }
            }
#ifdef __APPLE__
            if (room < 1024) return;
            const auto describe = [](const LocalChanges::FlushTiming& wait) -> Json {
                using Status = LocalChanges::Membership;
                if (wait.delivery == Status::pending) return {{"state", "pending"}};
                if (wait.delivery == Status::timed_out) {
                    Json result{{"state", "timed-out"}};
                    if (wait.waiting_on) result["waiting_on"] = wait.waiting_on;
                    return result;
                }
                if (wait.delivery != Status::quiet) return {{"state", "unavailable"}};
                return {{"state", "completed"}, {"serialization_ms", wait.serialized_ms},
                        {"native_ms", wait.native_ms}, {"callbacks_ms", wait.callbacks_ms}};
            };
            if (open) work["metadata_open_detail"] = describe(*open);
            if (close) work["metadata_close_detail"] = describe(*close);
#endif
        }
    };
    CheckpointTimings take_timings() { return std::exchange(timings_, {}); }

    bool reuse(const shin::context::RuntimeOptions& options, const fs::path& workspace, const std::string& key,
               Json& result, const fs::path& data = {}, bool change_pending = false) {
        namespace core = shin::context;
        const auto start = std::chrono::steady_clock::now();
        timings_ = {};
        miss_reason_ = "no-checkpoint";
        observation_failure_.clear();
        dropped_ = nullptr;
        const auto miss = [&](const char* reason) {
            miss_reason_ = reason;
            return false;
        };
        // The worker discards the session on every non-current reply. If this
        // exact binding survived a full check without a checkpoint, establish
        // observation synchronously on reconciliation. Otherwise fast checks
        // can repeatedly outrun a single slow native setup and never go idle.
        const bool reconcile = !checkpoint_ && !key_.empty() && key_ == key;
        if (!changes_ || key_ != key || !changes_->healthy()) {
            if (changes_ && !changes_->healthy()) observation_unavailable();
            else if (checkpoint_ && key_ != key) miss_reason_ = "binding-changed";
            reset_checkpoint();
            key_ = key;
            changes_.reset();
            // Reserve for opening a new monitor as well as the full Core pass.
            // Existing monitors do not need the extra allocation reserve.
            if (!local_refresh_descriptor_headroom(2 * kRefreshActiveDescriptorReserve)) return miss("descriptor-budget");
            core::RuntimeOptions watched;
            watched.root = options.root; watched.out_root = options.out_root;
            watched.profile = options.profile;
            const std::vector<fs::path> roots{options.root, options.out_root, workspace};
            changes_ = std::make_unique<LocalChanges>(local_refresh_monitor_roots(roots, true),
                [watched = std::move(watched), workspace, &source_changed = source_changed_](
                        const fs::path& path, bool directory) {
                    // A coalesced macOS stream also delivers uncertain ancestor
                    // events. They must invalidate the selected source subtree.
                    if ((directory && local_path_below(watched.root, path)) ||
                        local_source_relevant(watched, path, directory)) {
                        source_changed.store(true, std::memory_order_release);
                        return true;
                    }
                    const auto generated = watched.out_root / core::kGeneratedDir;
                    if (local_path_below(path, generated) || (directory && local_path_below(generated, path))) return true;
                    const auto control = generated.parent_path();
                    // Core may rewrite its derived freshness cache during a full
                    // check. It is not admission input; publication controls are.
                    if (path == control / ".shin-context-publishing" || path == control / ".shin-context-owner" ||
                        local_path_below(path, control / ".shin-context-backup")) return true;
                    for (const auto* input : {"qualification", "config", "lifecycle", "publication", "profile-revisions", "config-policy", "profile-location"}) {
                        const auto base = workspace / input;
                        if (local_path_below(path, base) || (directory && local_path_below(base, path))) return true;
                    }
                    return path == workspace / "state.json";
                }, std::function<void()>{}, local_refresh_monitor_roots(roots),
                reconcile ? LocalChanges::Start::required : LocalChanges::Start::optional);
            // WatchRoot can pin every ancestor of several roots. A failed or
            // expensive monitor must release those handles before full Core IO.
            if (!changes_->healthy()) {
                observation_unavailable();
                changes_.reset();
                return miss("observation-unavailable");
            }
            if (!local_refresh_descriptor_headroom(kRefreshActiveDescriptorReserve)) {
                changes_.reset();
                return miss("descriptor-budget");
            }
        }
        // A flush can complete before delivery of the receipt replacement.
        // This stamp can only veto reuse. A missing receipt needs a fresh
        // qualification, and the next pass must observe the saved file.
        const auto receipt = (data.empty() ? workspace : data) / "qualification/state.json";
        const auto previous = receipt_stamp_;
        receipt_stamp_ = receipt_stamp(receipt);
        if (checkpoint_ && (!receipt_stamp_ || receipt_stamp_ != previous)) {
            reset_checkpoint();
            miss_reason_ = "binding-changed";
        }
        // A previous edit can still be in flight while the stream opens.
        // Only establish a peer baseline AFTER draining it and BEFORE the
        // independent opening inventory. Keep later source events sticky.
        if (!checkpoint_ && !reconcile) {
            // No prior inventory is eligible. The fresh full read must not
            // depend on an unfinished drain or offer it as a peer witness.
            if (changes_->begin_observation()) {
                attempt_epoch_ = changes_->sequence();
                source_changed_.store(false, std::memory_order_release);
            } else {
                if (!changes_->healthy()) observation_unavailable();
                else miss_reason_ = "observation-deferred";
                changes_.reset();
            }
            return false;
        }
        // A change can veto the shortcut, never certify it. Normal idle
        // reconciliation and explicit retries keep their synchronous waits.
        const bool bounded = change_pending && checkpoint_ != nullptr;
        if (!deliver(timings_.open.emplace(), bounded)) return false;
        attempt_epoch_ = changes_->sequence();
        if (!checkpoint_ || !changes_->healthy() || attempt_epoch_ != qualified_epoch_) {
            if (!changes_->healthy()) observation_unavailable();
            else if (checkpoint_) miss_reason_ = "filesystem-event";
            reset_checkpoint();
            source_changed_.store(false, std::memory_order_release);
            return false;
        }
        try {
            const auto lock = core::lock_index_for_read(options.out_root);
            const auto cpu_start = RefreshCpu::sample();
            const auto verifying = std::chrono::steady_clock::now();
            timings_.checks = checkpoint_->verify(options);
            const auto verified = std::chrono::steady_clock::now();
            timings_.cpu = RefreshCpu::since(cpu_start);
            timings_.verify = std::chrono::duration<double, std::milli>(verified - verifying).count();
            if (!deliver(timings_.close.emplace(), bounded)) return false;
            if (!changes_->healthy() || changes_->sequence() != qualified_epoch_ ||
                receipt_stamp(receipt) != receipt_stamp_) {
                if (!changes_->healthy()) observation_unavailable();
                reset_checkpoint();
                return miss(changes_->healthy() ? "filesystem-event" : "observation-unavailable");
            }
            result = parse_json(result_);
            const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            auto& observation = result["observation"];
            observation["policy"] = "native-events-and-periodic-metadata-reconciliation";
            observation["verification_level"] = "source-inventory-and-metadata-observed";
            observation["content_reverified"] = false;
            observation["observed_at_ms"] = now_ms();
            observation["started_at_ms"] = observation.at("observed_at_ms").get<std::int64_t>() - static_cast<std::int64_t>(elapsed);
            observation["duration_ms"] = elapsed;
            result["rebuilt"] = false;
            result["prepared_new_snapshot"] = false;
            if (result.contains("recovered")) result["recovered"] = "";
            result["refresh_work"] = {{"idle_checkpoint_hit", true}, {"metadata_reconciliation_ms", elapsed},
                {"source_content_reverified", false}, {"generated_content_reverified", false}};
            const auto bytes = result.dump(2).size() + 1;
            if (bytes > 65536) {
                reset_checkpoint();
                return miss("response-budget");
            }
            // Never let optional timings crowd out the worker diagnostics
            // or turn a valid checkpoint into a full qualification.
            if (bytes + 512 <= 65536) timings_.append_to(result["refresh_work"], 65536 - bytes);
            return true;
        } catch (const std::exception&) {
            // The ordinary full path owns recovery and the exact refusal. A
            // metadata mismatch is never permission to accept changed content.
            reset_checkpoint();
            return miss("reconciliation-failed");
        }
    }

    // A fresh drain can confirm source membership only. A workspace event
    // still invalidates the idle checkpoint through the original epoch.
    LocalChanges::Membership confirm_sources() const noexcept {
        using Membership = LocalChanges::Membership;
        if (!changes_) return Membership::unavailable;
        if (source_changed_.load(std::memory_order_acquire)) return Membership::changed;
        const auto before = changes_->sequence();
        const auto status = changes_->membership_since(before);
        return source_changed_.load(std::memory_order_acquire) ? Membership::changed : status;
    }
    void remember(const shin::context::RuntimeOptions& options, const Json& result) {
        if (!changes_ || !receipt_stamp_ || !options.generation_admission || !result.value("ok", false) || result.value("phase", "") != "current" ||
            result.value("recovery_pending", false) || result.value("rebuilt", false) ||
            !result.contains("observation") || !result.at("observation").value("snapshot_current", false)) return;
        changes_->flush();
        if (!changes_->healthy()) {
            observation_unavailable();
            return;
        }
        if (changes_->sequence() != attempt_epoch_) return;
        try {
            checkpoint_ = options.generation_admission->idle_checkpoint(digest);
            if (!checkpoint_) {
                dropped_ = "metadata-budget";
                return;
            }
            result_ = result.dump();
            qualified_epoch_ = attempt_epoch_;
        } catch (const std::exception&) {
            // Compaction is optional. The completed full check still stands.
            reset_checkpoint();
        }
    }
    void reset_for_reconciliation() {
        // Retain only the binding for the next reconciliation. No watcher,
        // source membership witness or cached reply survives the eviction.
        changes_.reset();
        source_changed_.store(true, std::memory_order_release);
        reset_checkpoint();
        receipt_stamp_.reset();
        attempt_epoch_ = qualified_epoch_ = 0;
        timings_ = {};
        dropped_ = nullptr;
    }
    std::size_t weight() const {
        return checkpoint_ ? sizeof(*this) + checkpoint_->retained_bytes() + result_.capacity() + key_.capacity() + 2 : 0;
    }
    const char* take_miss_reason() { return std::exchange(miss_reason_, "not-eligible"); }
    std::string take_observation_failure() { return std::exchange(observation_failure_, {}); }
    const char* dropped() const { return dropped_; }
private:
    bool deliver(LocalChanges::FlushTiming& timing, [[maybe_unused]] bool bounded) {
#ifdef __APPLE__
        if (bounded) {
            if (changes_->flush_for_change(timing)) return true;
            if (timing.delivery == LocalChanges::Membership::unavailable) observation_unavailable();
            else miss_reason_ = "observation-deferred";
            // A delayed drain cannot serve as a peer witness for the new
            // full read, or seed a later checkpoint via remember().
            reset_checkpoint();
            changes_.reset();
            source_changed_.store(true, std::memory_order_release);
            return false;
        }
#endif
        changes_->flush(&timing);
        return true;
    }
    static std::optional<shin::context::FileMetadata> receipt_stamp(const fs::path& path) {
        try {
            if (fs::is_directory(fs::symlink_status(path.parent_path())) &&
                fs::is_regular_file(fs::symlink_status(path))) return shin::context::file_metadata(path);
        } catch (const std::exception&) {
            // The full qualification path owns all state errors and recovery.
        }
        return std::nullopt;
    }
    void observation_unavailable() {
        miss_reason_ = "observation-unavailable";
        const auto reason = changes_->failure_reason();
        if (observation_failure_.empty()) observation_failure_ = reason;
    }
    void reset_checkpoint() {
        checkpoint_.reset();
        std::string{}.swap(result_);
    }
    // Must outlive the callback owned by changes_.
    std::atomic<bool> source_changed_{true};
    std::unique_ptr<LocalChanges> changes_;
    std::unique_ptr<const shin::context::IdleGenerationCheckpoint> checkpoint_;
    std::optional<shin::context::FileMetadata> receipt_stamp_;
    std::string result_;
    std::string key_;
    std::string observation_failure_;
    std::uint64_t attempt_epoch_ = 0, qualified_epoch_ = 0;
    CheckpointTimings timings_;
    const char* miss_reason_ = "not-eligible";
    const char* dropped_ = nullptr;
};
}
