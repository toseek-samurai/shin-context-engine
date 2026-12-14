#pragma once
#include "local_project.h"

namespace shin::context { struct Profile; class GeneratedSnapshot; class GenerationAdmission; }

namespace shin::observer {
Json source_coverage_summary(const Json& manifest);
Json source_coverage_from_doctor(const Json& doctor);
struct LocalReaderQualification {
    std::shared_ptr<const shin::context::GeneratedSnapshot> snapshot;
    const shin::context::GenerationAdmission* admission = nullptr;
    bool prepare_source_discovery = true;
    std::function<void(const std::string&)> progress;
};
// One serial, process-owned reader. Preparation is admitted by local_project;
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
    bool can_retain_sources() const;
    // A null selection yields to ordinary admission without delivering evidence.
    Json execute(const LocalProjectRequest& request, bool selected_only = false);
    Json description() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
