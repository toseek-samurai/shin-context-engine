#include "shin/observer/macos_compatibility.h"
#include "shin/observer/local_updates.h"
#include "shin/observer/updater_bundle.h"
#include <iostream>
using namespace shin::observer;
namespace {
void check(bool ok,const char* reason){if(!ok)throw std::runtime_error(reason);}
template<class Operation> void rejects(const char* code,Operation operation) {
    try { operation(); } catch(const Error& error) { check(error.code==code,"unexpected refusal");return; }
    throw std::runtime_error("unsafe JSON accepted");
}
Json release(const std::string& version,bool preview=true) {
    const auto tag="v"+version,name="shin-local-"+version+"-macos-arm64.zip";
    const std::string base="https://github.com/toseek-samurai/shin-context-engine/releases/";
    return {{"tag_name",tag},{"draft",false},{"prerelease",preview},{"html_url",base+"tag/"+tag},{"assets",Json::array({
        {{"name",name},{"state","uploaded"},{"size",1000},{"digest","sha256:"+std::string(64,'a')},{"browser_download_url",base+"download/"+tag+"/"+name}},
        {{"name",name+".sha256"},{"state","uploaded"},{"size",110},{"browser_download_url",base+"download/"+tag+"/"+name+".sha256"}}
    })}};
}
void macos_release_selection() {
    const auto current = "2.0.5-dev.16";
    const auto make = [](const std::string& version, const std::string& suffix) {
        auto item = release(version);
        auto& assets = item["assets"];
        for (const auto* stem : {"shin-local-", "shin-updater-v1-"}) {
            const auto base = std::string(stem) + (stem == std::string("shin-local-") ? version + "-" : "");
            for (std::size_t i = 0; i < 2; ++i) {
                auto asset = assets[i];
                const auto name = base + "macos-arm64" + suffix + ".zip" + (i ? ".sha256" : "");
                asset["name"] = name;
                asset["browser_download_url"] = "https://github.com/toseek-samurai/shin-context-engine/releases/download/v" +
                    version + "/" + name;
                if (base.starts_with("shin-local-")) assets[i] = asset;
                else assets.push_back(asset);
            }
        }
        return item;
    };
    const auto regular = make("2.0.5-dev.17", "");
    const auto future = make("2.0.5-dev.18", "-min26.1.2");
    for (auto kind : {MacOSPayload::kit, MacOSPayload::updater, MacOSPayload::homebrew_transition}) {
        const auto select = [&](Json feed, MacOSVersion host) {
            return select_macos_release(feed, current, kind, host);
        };
        const auto blocked = select(Json::array({future}), {26, 1, 1});
        check(!blocked.at("available") && blocked.at("reason") == "update-macos-incompatible" &&
              blocked.at("minimum_macos") == "26.1.2" && !blocked.contains("revision"), "incompatible offer");
        const auto old = select(Json::array({regular, future}), {15, 0, 0});
        check(old.at("version") == "2.0.5-dev.17" && old.at("minimum_macos") == "15.0", "compatible fallback");
        check(select(Json::array({future, regular}), {15, 7, 1}) == old, "fallback depends on release order");
        check(!select(Json::array({regular}), {14, 7, 0}).at("available"), "legacy kit offered below baseline");
        const auto next = select(Json::array({regular, future}), {26, 1, 2});
        check(next.at("version") == "2.0.5-dev.18" && next.at("minimum_macos") == "26.1.2" &&
              next.at("archive_name").get<std::string>().ends_with("-min26.1.2.zip"), "exact minimum rejected");
        const auto renamed = select(Json::array({make("2.0.5-dev.18", "-min26.0")}), {26, 1, 2});
        check(renamed.at("revision") != next.at("revision"), "changed minimum retained approval");
        for (const auto* bad : {"-min", "-min26", "-min15.0", "-min26.0.0", "-min026.1",
                                "-min26.256", "-min26.a", "-min26.0/other", "-min26.0.1.2"}) {
            const auto invalid = select(Json::array({make("2.0.5-dev.18", bad)}), {26, 1, 2});
            check(!invalid.at("available") && !invalid.contains("reason"), "malformed minimum accepted");
        }
        auto mismatch = future;
        const auto legacy = make("2.0.5-dev.18", "");
        for (int i = 2; i < 4; ++i) mismatch["assets"][i] = legacy.at("assets").at(i);
        check(!select(Json::array({mismatch}), {26, 1, 2}).at("available"), "mixed kit/updater floors");
    }
}
void refused(Json r){check(!select_local_release(Json::array({r}),"2.0.5-dev.16").at("available"),"unsafe release offered");}
Json windows_release(const std::string& version) {
    auto r=release(version);
    r["assets"]=Json::array();
    for (const auto* suffix:{".msi",".zip"}) {
        const auto name="shin-desktop-"+version+"-windows-AMD64"+suffix;
        const auto base="https://github.com/toseek-samurai/shin-context-engine/releases/download/v"+version+"/";
        r["assets"].push_back({{"name",name},{"state","uploaded"},{"size",1000},{"digest","sha256:"+std::string(64,'a')},{"browser_download_url",base+name}});
        r["assets"].push_back({{"name",name+".sha256"},{"state","uploaded"},{"size",110},{"browser_download_url",base+name+".sha256"}});
    }
    return r;
}
void windows_release_selection() {
    const auto a=windows_release("2.0.5-dev.17"),b=windows_release("2.0.5-dev.100");
    const auto selected=select_windows_release(Json::array({b,release("2.0.5-dev.200"),a}),"2.0.5-dev.16");
    check(selected.at("version")=="2.0.5-dev.100" && selected.at("archive_name")=="shin-desktop-2.0.5-dev.100-windows-AMD64.msi","Windows MSI/version selection failed");
    check(selected.at("checksum_url")==selected.at("archive_url").get<std::string>()+".sha256","Windows checksum is not paired");
    check(!select_windows_release(Json::array({a}),"2.0.5-dev.17").at("available"),"same Windows version offered");
    check(!select_windows_release(Json::array({a}),"2.0.4").at("available"),"Windows stable receives preview");
    check(!select_local_release(Json::array({a}),"2.0.5-dev.16").at("available"),"Windows MSI offered to macOS");
    for (std::size_t asset=0;asset<4;++asset) {
        auto r=a;r["assets"].erase(asset);
        check(!select_windows_release(Json::array({r}),"2.0.5-dev.16").at("available"),"incomplete Windows release offered");
        r=a;r["assets"].push_back(r["assets"][asset]);
        check(!select_windows_release(Json::array({r}),"2.0.5-dev.16").at("available"),"ambiguous Windows release offered");
        r=a;r["assets"][asset]["browser_download_url"]="https://example.invalid/file";
        check(!select_windows_release(Json::array({r}),"2.0.5-dev.16").at("available"),"foreign Windows asset offered");
        r=a;r["assets"][asset]["size"]=0;
        check(!select_windows_release(Json::array({r}),"2.0.5-dev.16").at("available"),"empty Windows asset offered");
    }
    for (std::size_t asset:{0U,2U}) {
        auto r=a;r["assets"][asset]["digest"]="sha256:"+std::string(64,'z');
        check(!select_windows_release(Json::array({r}),"2.0.5-dev.16").at("available"),"invalid Windows digest offered");
    }
}
}
int main()try {
    windows_release_selection();
    macos_release_selection();
    auto a=release("2.0.5-dev.17"),b=release("2.0.5-dev.100");
    const auto selected=select_local_release(Json::array({a,b,release("2.0.5-dev.9")}),"2.0.5-dev.16");
    check(selected.at("version")=="2.0.5-dev.100","lexical version sorting");
    check(selected.at("revision")==select_local_release(Json::array({b,a}),"2.0.5-dev.16").at("revision"),"offer is order-dependent");
    check(!select_local_release(Json::array({a}),"2.0.5-dev.17").at("available"),"same version offered");
    check(select_homebrew_transition_release(Json::array({a}),"2.0.5-dev.17").at("version")=="2.0.5-dev.17",
        "Homebrew transfer needs a native kit for the installed version");
    check(!select_homebrew_transition_release(Json::array({a}),"2.0.5-dev.18").at("available"),
        "Homebrew transfer offered a downgrade");
    check(!select_homebrew_transition_release(Json::array({a}),"2.0.4").at("available"),
        "Homebrew transfer changed the stable release channel");
    check(!select_local_release(Json::array({a}),"2.0.4").at("available"),"stable receives preview");
    check(select_local_release(Json::array({release("2.0.5",false)}),"2.0.5-rc.1").at("available"),"preview cannot graduate to stable");
    auto r=a;r["draft"]=true;refused(r);
    r=a;r["prerelease"]=false;refused(r);
    r=a;r["tag_name"]="v2.0.5-dev.017";refused(r);
    r=a;r["assets"].erase(1);refused(r);
    r=a;r["assets"][0]["browser_download_url"]="https://example.invalid/payload";refused(r);
    r=a;r["html_url"]="https://example.invalid/release";refused(r);
    r=a;r["assets"][0]["digest"]="sha256:"+std::string(64,'g');refused(r);
    r=a;r["assets"][0]["size"]=129U*1024*1024;refused(r);
    r=a;r["assets"].push_back(r["assets"][0]);refused(r);
    r=a;r["assets"][0]["state"]="new";refused(r);
    auto changed=a;changed["assets"][0]["digest"]="sha256:"+std::string(64,'b');
    check(select_local_release(Json::array({a}),"2.0.5-dev.16").at("revision")!=select_local_release(Json::array({changed}),"2.0.5-dev.16").at("revision"),"changed archive retained approval");
    auto updater=release("2.0.5-dev.99");
    const std::string updater_url="https://github.com/toseek-samurai/shin-context-engine/releases/download/v2.0.5-dev.99/";
    updater["assets"][0]["name"]=updater_archive_name;updater["assets"][0]["browser_download_url"]=updater_url+updater_archive_name;
    updater["assets"][1]["name"]=std::string(updater_archive_name)+".sha256";updater["assets"][1]["browser_download_url"]=updater_url+updater_archive_name+".sha256";
    check(select_updater_release(Json::array({updater}),"2.0.5-dev.16").at("available"),"updater selection depends on a kit archive");
    check(!select_local_release(Json::array({updater}),"2.0.5-dev.16").at("available"),"updater mistaken for a kit");
    // GitHub's full release metadata exceeds the local-state budget. Both
    // consumers must accept it without changing the offer or parser safeguards.
    auto feed=Json::array({a,updater});
    feed[0]["body"]=std::string(300U*1024U,'x');
    auto text=feed.dump();
    check(text.size()>kMaximumStateBytes && text.size()<kMaximumReleaseFeedBytes,"fixture misses feed-only byte range");
    rejects("json-too-large",[&]{(void)parse_json(text);});
    const auto parsed=parse_release_feed(text);
    check(select_local_release(parsed,"2.0.5-dev.16")==select_local_release(Json::array({a}),"2.0.5-dev.16"),"metadata changed kit offer");
    check(select_updater_release(parsed,"2.0.5-dev.16")==select_updater_release(Json::array({updater}),"2.0.5-dev.16"),"metadata changed updater offer");
    text.resize(kMaximumReleaseFeedBytes,' ');
    check(parse_release_feed(text)==feed,"exact feed byte limit refused");
    rejects("json-too-large",[&]{(void)parse_release_feed(text+" ");});
    const auto padding=std::string(kMaximumStateBytes,' ');
    for(const auto& invalid:std::vector<std::string>{"[{\"draft\":true,\"draft\":false}]", "[{\"asset\":{\"size\":1,\"size\":2}}]",
            std::string(33,'[')+"0"+std::string(33,']'), "[", "[] true"})
        rejects("invalid-json",[&]{(void)parse_release_feed(padding+invalid);});
    rejects("update-release-invalid",[&]{(void)select_local_release(parse_release_feed("{}"),"2.0.5-dev.16");});
    rejects("update-release-invalid",[&]{(void)select_updater_release(Json(std::vector<Json>(31,a)),"2.0.5-dev.16");});
    const auto root=std::string("shin-local-2.0.5-dev.17-macos-arm64");
    const auto listing=root+"/\n"+root+"/shin-kit.json\n"+root+"/bin/shin-ce\n";
    verify_release_listing(listing,"2.0.5-dev.17");
    for(const auto& extra:std::vector<std::string>{"/tmp/escape", "../escape", "wrong/root", root+"/../escape", root+"/bin/shin-ce"}) {
        bool failed=false;try{verify_release_listing(listing+extra+"\n","2.0.5-dev.17");}catch(const Error&){failed=true;}
        check(failed,"unsafe or duplicate archive path accepted");
    }
    std::cout<<"release selection, channel, assets, approval digest and archive paths passed\n";
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
