#pragma once
#include "local_project.h"
#include <string_view>

namespace shin::context { struct Profile; class GeneratedSnapshot; class GenerationAdmission; struct PreloadedSourceCache; }

namespace shin::observer {
struct LocalReadLane;
struct LocalReaderQualification {
    std::shared_ptr<const shin::context::GeneratedSnapshot> snapshot;
    std::shared_ptr<const shin::context::GenerationAdmission> admission;
    bool prepare_source_discovery = true;
    std::function<void(const std::string&)> progress;
    shin::context::PreloadedSourceCache* preloaded_cache = nullptr;
    std::string_view committed_seal = {};
};
// Process-owned generation. Full automatic reads can share its immutable
// snapshot. Edit selections, inspection and lifecycle transitions are serial.
// Full readers require qualification; retained readers require the explicit
// approved profile and selected-source verification with partial coverage.
class LocalQuerySession {
public:
    LocalQuerySession(const Config& config, const fs::path& workspace, const fs::path& cache, const Json& status,
                      std::function<void()> verify_authority, const shin::context::Profile* approved_profile = nullptr,
                      LocalReaderQualification qualification = {});
    ~LocalQuerySession();
    LocalQuerySession(const LocalQuerySession&) = delete;
    LocalQuerySession& operator=(const LocalQuerySession&) = delete;
    bool observed_unchanged();
    // A scheduling hint only. Never admits a lookup or establishes freshness.
    bool idle_change_pending();
    bool can_retain_sources() const;
    // Once per serial reader, without changing its snapshot or readiness.
    void release_for_selection() noexcept;
    enum class ReadMode { current, notify_on_edit, selected_only, published_first };
    // A deferred lookup returns null before delivering any evidence.
    Json execute(const LocalProjectRequest& request, ReadMode mode = ReadMode::current,
                 std::string_view selection_inventory = {}, std::string_view selection_edits = {},
                 const std::function<void()>& edit_progress = {}, Json* reader_intervals = nullptr,
                 LocalReadLane* lane = nullptr);
    Json description() const;
private:
    friend Json local_project(const LocalProjectRequest&);
    void take_classifications();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
