#pragma once

#include "io.h"
#include <array>
#include <optional>
#include <string_view>

namespace shin::observer {
using MacOSVersion = std::array<unsigned, 3>;
inline constexpr MacOSVersion macos_preview_floor{15, 0, 0};
enum class MacOSPayload { kit, updater, homebrew_transition };

// Public names without a minimum are permanently reserved for the original
// baseline. A higher minimum needs distinct names for both ZIPs and checksums.
struct MacOSAsset {
    std::string name;
    MacOSVersion minimum;
};
std::optional<MacOSAsset> macos_asset(const Json& assets, const std::string& version, bool updater);
std::string macos_version_text(const MacOSVersion& version);
MacOSVersion macos_system_version();
Json select_macos_release(const Json& releases, const std::string& current,
                          MacOSPayload payload, const MacOSVersion& host);

#ifdef __APPLE__
// Operate on the same bytes already read and hashed for the inventory.
void verify_macos_image(std::string_view bytes, bool library, const MacOSVersion& host);
#endif
} // namespace shin::observer
