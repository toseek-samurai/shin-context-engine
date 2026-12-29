#pragma once

#include "context_types.h"

namespace shin::context {

enum class ProfilePolicyScope { live_project, definition };

struct WorktreeInventory;
// Close the observation and check all strict profile constraints against
// that same live selection. The caller still checks the policy definition.
ProfileCheckResult validate_profile_at_close(const RuntimeOptions& options, const WorktreeInventory& inventory);

// Read-only local profile projection, not an authorization or activation API.
Json inspect_profile_policy(const fs::path& root, const fs::path& profile_dir,
                            const std::string& profile_id,
                            const std::optional<std::string>& expected_hash = std::nullopt,
                            ProfilePolicyScope scope = ProfilePolicyScope::live_project);
int run_profile_policy(const RuntimeOptions& options, const std::vector<std::string>& args);

} // namespace shin::context
