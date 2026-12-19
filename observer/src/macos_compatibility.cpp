#include "shin/observer/macos_compatibility.h"
#include "shin/observer/observer.h"
#include "shin/observer/updater_bundle.h"
#include <charconv>
#ifdef __APPLE__
#include <cstring>
#include <mach-o/loader.h>
#include <sys/sysctl.h>
#endif

namespace shin::observer {
namespace {
std::optional<MacOSVersion> parse_version(std::string_view text) {
    MacOSVersion result{};
    for (std::size_t i = 0; i < result.size(); ++i) {
        const auto end = text.find('.');
        const auto part = text.substr(0, end);
        if (part.empty() || part.size() > 3 || (part.size() > 1 && part.front() == '0')) return {};
        const auto stop = part.data() + part.size();
        const auto parsed = std::from_chars(part.data(), stop, result[i]);
        if (parsed.ec != std::errc{} || parsed.ptr != stop || result[i] > 255) return {};
        if (end == text.npos) {
            if (!i) return {};
            return result;
        }
        text.remove_prefix(end + 1);
    }
    return {};
}
} // namespace

std::string macos_version_text(const MacOSVersion& version) {
    auto value = std::to_string(version[0]) + "." + std::to_string(version[1]);
    if (version[2]) value += "." + std::to_string(version[2]);
    return value;
}

std::optional<MacOSAsset> macos_asset(const Json& assets, const std::string& version, bool updater) {
    const std::string kit = "shin-local-" + version + "-macos-arm64";
    constexpr std::string_view engine = std::string_view(updater_archive_name).substr(0,
        std::string_view(updater_archive_name).size() - 4);
    std::optional<MacOSVersion> minimum;
    std::string selected;
    for (const auto& asset : assets) {
        const auto name = asset.value("name", "");
        std::string_view tail = name;
        const bool is_engine = tail.starts_with(engine);
        if (!is_engine && !tail.starts_with(kit)) continue;
        tail.remove_prefix(is_engine ? engine.size() : kit.size());
        if (tail.ends_with(".sha256")) tail.remove_suffix(7);
        if (!tail.ends_with(".zip")) continue;
        tail.remove_suffix(4);
        auto floor = macos_preview_floor;
        if (!tail.empty()) {
            if (!tail.starts_with("-min")) return {};
            tail.remove_prefix(4);
            const auto parsed = parse_version(tail);
            if (!parsed || *parsed <= macos_preview_floor || macos_version_text(*parsed) != tail) return {};
            floor = *parsed;
        }
        // One floor per release, including the checksum names. The bootstrap
        // and the kit resolver must never disagree on eligibility.
        if (minimum && *minimum != floor) return {};
        minimum = floor;
        if (is_engine == updater && name.ends_with(".zip")) {
            if (!selected.empty()) return {};
            selected = name;
        }
    }
    if (!minimum || selected.empty()) return {};
    return MacOSAsset{std::move(selected), *minimum};
}

MacOSVersion macos_system_version() {
#ifdef __APPLE__
    static const auto host = [] {
        char buffer[64]{};
        std::size_t size = sizeof(buffer);
        if (sysctlbyname("kern.osproductversion", buffer, &size, nullptr, 0) == 0 &&
            size > 1 && size <= sizeof(buffer) && buffer[size - 1] == '\0') {
            if (auto parsed = parse_version({buffer, size - 1})) return *parsed;
        }
        throw Error("update-macos-version-unknown", "Cannot determine the macOS version. Installation was not started.");
    }();
    return host;
#else
    // Portable release-feed tests have no Darwin host. Native install paths
    // are built only on Apple platforms.
    return macos_preview_floor;
#endif
}

#ifdef __APPLE__
void verify_macos_image(std::string_view bytes, bool library, const MacOSVersion& host) {
    // Native kits contain thin Mach-O images. No Xcode tools or execution of
    // the candidate are needed to inspect its minimum deployment target.
    const auto require = [](bool valid) {
        if (!valid) throw Error("update-macos-image-invalid", "Invalid macOS executable or library in this update.");
    };
    mach_header_64 header{};
    require(bytes.size() >= sizeof(header));
    std::memcpy(&header, bytes.data(), sizeof(header));
    bytes.remove_prefix(sizeof(header));
    require(header.magic == MH_MAGIC_64 && header.cputype == CPU_TYPE_ARM64 &&
            header.filetype == (library ? MH_DYLIB : MH_EXECUTE) && header.sizeofcmds <= bytes.size() &&
            header.ncmds <= header.sizeofcmds / sizeof(load_command));
    auto commands = bytes.substr(0, header.sizeofcmds);
    std::uint32_t minimum = 0;
    for (std::uint32_t i = 0; i < header.ncmds; ++i) {
        load_command cmd{};
        require(commands.size() >= sizeof(cmd));
        std::memcpy(&cmd, commands.data(), sizeof(cmd));
        require(cmd.cmdsize >= sizeof(cmd) && cmd.cmdsize <= commands.size() && cmd.cmdsize % 8 == 0);
        if (cmd.cmd == LC_BUILD_VERSION) {
            build_version_command build{};
            require(!minimum && cmd.cmdsize >= sizeof(build));
            std::memcpy(&build, commands.data(), sizeof(build));
            require(build.platform == PLATFORM_MACOS && build.minos != 0 &&
                    build.ntools == (cmd.cmdsize - sizeof(build)) / sizeof(build_tool_version));
            minimum = build.minos;
        }
        commands.remove_prefix(cmd.cmdsize);
    }
    require(commands.empty() && minimum != 0);
    const MacOSVersion required{minimum >> 16, (minimum >> 8) & 255U, minimum & 255U};
    if (required > host)
        throw Error("update-macos-incompatible", "This update requires macOS " + macos_version_text(required) +
                    " or later. The current installation is preserved.");
}
#endif
} // namespace shin::observer
