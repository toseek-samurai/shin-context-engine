#pragma once
#include "local_project.h"

namespace shin::observer {
Json serve_local_projects(const LocalProjectRequest& request, const std::vector<fs::path>& roots,
                          const fs::path& executable, const std::function<bool()>& stopped, bool registered = false, bool supervised = false,
                          const std::function<void()>& started = {}, const Json& usage_sources = nullptr,
                          LocalCoordinator* coordinator = nullptr);
std::unique_ptr<StateStore> lock_local_service_control(const fs::path& home);
Json start_local_service(const LocalProjectRequest& request, const fs::path& executable);
Json stop_local_service(const fs::path& home);
Json initialize_local_service(const LocalProjectRequest& request, const fs::path& executable);
Json detach_local_service(const LocalProjectRequest& request);
Json request_local_service(const LocalProjectRequest& request, const std::function<bool()>& cancelled = {});
Json request_local_monitor_status(const fs::path& home, const std::function<bool()>& cancelled = {},
                                  bool include_project_searches = false);
// Restricted update channel: only status or stop, both versions pinned to the verified kit.
Json control_local_service_for_update(const fs::path& home, const std::string& observer_version, bool stop, const std::string& core_version = SHIN_VERSION);
Json qualify_local_project(const LocalProjectRequest& request, const fs::path& executable,
                           const std::function<bool()>& cancelled = {});
int local_service_worker();
int local_refresh_worker();
int local_resident_worker();
} // namespace shin::observer
