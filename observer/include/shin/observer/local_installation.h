#pragma once
#include "io.h"

namespace shin::observer {
// Only complete, extracted kits are installable. Full uninstall requires a reviewed plan.
Json local_installation(int argc, char** argv, const fs::path& user_home, char** environment);
struct LocalInstallationInspection {
    Json status;
    std::string receipt_sha256;
};
// Bind the verified status and manifest identity to the exact receipt bytes.
LocalInstallationInspection inspect_local_installation(const fs::path& prefix, const fs::path& user_home);
// Verify a staged complete kit before any downloaded executable is invoked.
Json verify_local_kit(const fs::path& path);
#ifdef __APPLE__
// Used by the verified Homebrew handoff while it holds the service start lock.
// This writes the normal native installer claim without relocating project data.
void claim_homebrew_installation(const fs::path& prefix, const fs::path& bin,
                                const fs::path& home, const fs::path& user,
                                const std::string& home_identity);
void release_homebrew_installation(const fs::path& prefix, const fs::path& home);
// Return the already-approved scope if a native removal was interrupted.
std::optional<bool> pending_local_uninstall(const fs::path& executable);
#endif
// Only the service bootstrap may enter an installed payload during activation.
std::optional<fs::path> installed_local_home(const fs::path& executable, bool startup = false);
void check_local_installation_home(const fs::path& home, const fs::path& executable, bool startup = false);
class LocalInstallationGuard {
public:
    explicit LocalInstallationGuard(int descriptor) : descriptor_(descriptor) {}
    ~LocalInstallationGuard();
    LocalInstallationGuard(const LocalInstallationGuard&) = delete;
    LocalInstallationGuard& operator=(const LocalInstallationGuard&) = delete;
private:
    int descriptor_;
};
std::unique_ptr<LocalInstallationGuard> lock_local_installation(const fs::path& executable, bool startup = false);
} // namespace shin::observer
