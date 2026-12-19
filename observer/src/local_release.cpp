#include "shin/observer/macos_compatibility.h"
#include "shin/observer/local_updates.h"
#include "shin/observer/updater_bundle.h"
#include "shin/observer/observer.h"
#include <array>
#include <regex>
#include <set>
#include <sstream>
namespace shin::observer {
namespace {
using Version = std::array<unsigned long, 5>;
std::optional<Version> version(const std::string& text) {
    static const std::regex pattern(R"(^((0|[1-9][0-9]{0,8}))\.((0|[1-9][0-9]{0,8}))\.((0|[1-9][0-9]{0,8}))(?:-(dev|rc)\.((0|[1-9][0-9]{0,8})))?$)");
    std::smatch match;
    if (!std::regex_match(text, match, pattern)) return {};
    return Version{std::stoul(match[1]),std::stoul(match[3]),std::stoul(match[5]),
        match[7] == "dev" ? 0UL : match[7] == "rc" ? 1UL : 2UL,
        match[8].matched ? std::stoul(match[8]) : 0UL};
}
void require(bool ok) { if (!ok) throw Error("update-release-invalid", "The release metadata or archive is not a complete supported kit."); }
}
bool release_is_newer(const std::string& candidate, const std::string& current) {
    const auto next=version(candidate), before=version(current);
    return next && before && *next>*before;
}
namespace {
Json select_release(const Json& releases, const std::string& current, bool updater, bool windows = false,
                    bool transfer = false, MacOSVersion host = macos_preview_floor) {
    const auto installed=version(current);
    require(installed.has_value() && releases.is_array() && releases.size() <= 30);
    Json result{{"ok",true},{"current_version",current},{"available",false},{"channel",(*installed)[3] == 2 ? "stable" : "preview"}};
    auto newest=*installed;
    std::optional<MacOSVersion> blocked;
    for (const auto& release:releases) {
        try {
            if (!release.is_object() || release.at("draft").get<bool>()) continue;
            const auto tag=release.at("tag_name").get<std::string>();
            if (tag.empty() || tag.front()!='v') continue;
            const auto next=version(tag.substr(1));
            if (!next || *next<newest || (!updater && *next==newest && (!transfer || result.at("available")==true)) ||
                (release.at("prerelease").get<bool>() != ((*next)[3]!=2)) ||
                ((*installed)[3]==2 && (*next)[3]!=2)) continue;
            const auto page="https://github.com/toseek-samurai/shin-context-engine/releases/tag/"+tag;
            if (release.at("html_url")!=page || !release.at("assets").is_array() || release.at("assets").size()>20) continue;
            const auto mac = windows ? std::optional<MacOSAsset>{}
                                     : macos_asset(release.at("assets"), tag.substr(1), updater);
            if (!windows && !mac) continue;
            const auto name = windows ? "shin-desktop-"+tag.substr(1)+"-windows-AMD64.msi" : mac->name;
            const auto download="https://github.com/toseek-samurai/shin-context-engine/releases/download/"+tag+"/";
            Json archive,checksum;
            bool duplicate=false;
            for (const auto& asset:release.at("assets")) {
                if (asset.value("name","")!=name && asset.value("name","")!=name+".sha256") continue;
                auto& destination=asset.at("name")==name ? archive : checksum;
                if (!destination.is_null()) {duplicate=true;break;}
                destination=asset;
            }
            if (duplicate || archive.is_null() || checksum.is_null()) continue;
            const auto hash=archive.at("digest").get<std::string>();
            if (hash.size()!=71 || hash.substr(0,7)!="sha256:" || hash.substr(7).find_first_not_of("0123456789abcdef")!=std::string::npos ||
                archive.at("state")!="uploaded" || checksum.at("state")!="uploaded" ||
                archive.at("browser_download_url")!=download+name || checksum.at("browser_download_url")!=download+name+".sha256") continue;
            const auto bytes=archive.at("size").get<std::uint64_t>();
            if (!bytes || bytes>(updater ? updater_archive_limit : 128U*1024*1024) || checksum.at("size").get<std::uint64_t>()>512) continue;
            if (windows) {
                // The guarded Windows publisher ships both complete formats.
                // Do not offer an MSI from an incomplete or ambiguous release.
                const auto zip_name="shin-desktop-"+tag.substr(1)+"-windows-AMD64.zip";
                Json zip,zip_checksum;
                for (const auto& asset:release.at("assets")) {
                    if (asset.value("name","")!=zip_name && asset.value("name","")!=zip_name+".sha256") continue;
                    auto& destination=asset.at("name")==zip_name ? zip : zip_checksum;
                    if (!destination.is_null()) {duplicate=true;break;}
                    destination=asset;
                }
                if (duplicate || zip.is_null() || zip_checksum.is_null() || !checksum.at("size").get<std::uint64_t>()) continue;
                const auto zip_hash=zip.at("digest").get<std::string>();
                if (zip_hash.size()!=71 || zip_hash.substr(0,7)!="sha256:" || zip_hash.substr(7).find_first_not_of("0123456789abcdef")!=std::string::npos ||
                    zip.at("state")!="uploaded" || zip_checksum.at("state")!="uploaded" ||
                    zip.at("browser_download_url")!=download+zip_name || zip_checksum.at("browser_download_url")!=download+zip_name+".sha256" ||
                    !zip.at("size").get<std::uint64_t>() || zip.at("size").get<std::uint64_t>()>128U*1024*1024 ||
                    !zip_checksum.at("size").get<std::uint64_t>() || zip_checksum.at("size").get<std::uint64_t>()>512) continue;
            }
            if (mac && mac->minimum > host) {
                if (*next > *installed && (!blocked || mac->minimum < *blocked)) blocked = mac->minimum;
                continue;
            }
            if (mac) result["minimum_macos"] = macos_version_text(mac->minimum);
            newest=*next;
            result.update({{"available",true},{"version",tag.substr(1)},{"release_url",page},{"archive_url",download+name},
                {"checksum_url",download+name+".sha256"},{"archive_name",name},{"sha256",hash.substr(7)},{"bytes",bytes}});
        } catch (const Json::exception&) { continue; }
    }
    if (blocked && newest == *installed && (!transfer || !result.value("available", false))) {
        return {{"ok",true},{"available",false},{"current_version",current},{"channel",result.at("channel")},
                {"reason","update-macos-incompatible"},{"minimum_macos",macos_version_text(*blocked)}};
    }
    if (result.at("available")==true) result["revision"]=digest(result.dump());
    return result;
}
} // namespace
Json parse_release_feed(const std::string& text) { return parse_json(text, kMaximumReleaseFeedBytes); }
Json select_macos_release(const Json& releases, const std::string& current,
                          MacOSPayload payload, const MacOSVersion& host) {
    return select_release(releases, current, payload == MacOSPayload::updater, false,
                          payload == MacOSPayload::homebrew_transition, host);
}
Json select_local_release(const Json& releases, const std::string& current) {
    return select_macos_release(releases, current, MacOSPayload::kit, macos_system_version());
}
Json select_homebrew_transition_release(const Json& releases, const std::string& current) {
    return select_macos_release(releases, current, MacOSPayload::homebrew_transition, macos_system_version());
}
Json select_windows_release(const Json& releases, const std::string& current) { return select_release(releases, current, false, true); }
Json select_updater_release(const Json& releases, const std::string& current) {
    return select_macos_release(releases, current, MacOSPayload::updater, macos_system_version());
}
void verify_release_listing(const std::string& listing,const std::string& release) {
    require(version(release).has_value() && listing.size()<=256U*1024);
    const std::string root="shin-local-"+release+"-macos-arm64";
    std::set<std::string> seen;std::istringstream input(listing);std::string line;
    while (std::getline(input,line)) {
        require(!line.empty() && line.size()<=2048 && line.find_first_of("\\\r\t") == std::string::npos && line.find('\0')==std::string::npos);
        if (line.back()=='/') line.pop_back();
        const fs::path path(line);
        require(!path.is_absolute() && path.lexically_normal()==path &&
            (line==root || line.starts_with(root+"/")) && seen.insert(line).second && seen.size()<=2048);
        for (const auto& part:path) require(part!=".." && part!="." && !part.empty());
    }
    require(seen.contains(root+"/shin-kit.json") && seen.contains(root+"/bin/shin-ce"));
}
} // namespace shin::observer
