#include "shin/observer/local_project.h"
#include "shin/observer/local_worker.h"
#include "shin/observer/local_worker_process.h"
#include "shin/observer/local_service.h"
#include "context_internal.h"
#include "source_discovery.h"
#include "incremental_sources.h"
#include "execution_io.h"
#include "../src/local_refresh_guard.h"
#include "../src/local_refresh_session.h"
#include "../src/local_refresh_deadline.h"
#include "../src/local_index_rebuild.h"
#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <thread>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif
#ifdef _WIN32
#include "../../tests/core/windows_private_acl.h"
#endif

namespace {
using namespace shin::observer;
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
void write(const fs::path& path, const std::string& value) {
    std::ofstream out(path, std::ios::binary); out << value; out.close();
    check(!out.fail(), "fixture write failed");
}
struct Fixture {
    fs::path base = fs::canonical(fs::temp_directory_path());
    fs::path path = base / ("shin-idle-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Fixture() { ensure_private_directory(path, true); }
    ~Fixture() {
        if (path.parent_path() == base && path.filename().string().starts_with("shin-idle-")) {
            std::error_code ignored; fs::remove_all(path, ignored);
        }
    }
};
bool hit(const Json& result) { return result.value("refresh_work", Json::object()).value("idle_checkpoint_hit", false); }
Json payload(const LocalProjectRequest& request, const std::string& worktree = "") {
    return {{"schema_version", "shin.local-refresh.v1"}, {"version", SHIN_OBSERVER_VERSION}, {"core_version", SHIN_VERSION},
        {"root", request.root.string()}, {"home", request.home.string()}, {"root_identity", directory_identity(request.root)},
        {"workspace_identity", directory_identity(request.home / "projects" / digest(request.root.string()), true)}, {"worktree", worktree}};
}
Json current(LocalRefreshWorker& worker, const LocalProjectRequest& request) {
    std::string worktree;
    for (int attempt = 0; attempt < 5; ++attempt) {
        auto result = worker.execute(payload(request, worktree), [] { return false; });
        if (!result.value("ok", false)) throw std::runtime_error(result.dump());
        if (result.value("phase", "") == "current") return result;
        check(result.value("phase", "") == "coalescing", "unexpected refresh state");
        worktree = result.at("observation").at("worktree_id");
    }
    throw std::runtime_error("refresh did not settle");
}
Json warm(LocalRefreshWorker& worker, const LocalProjectRequest& request) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        auto result = current(worker, request);
        if (hit(result)) return result;
    }
    throw std::runtime_error("unchanged refresh never reused its checkpoint");
}
LocalProjectRequest project(const fs::path& base, const fs::path& profiles, const std::string& name, int value) {
    LocalProjectRequest request; request.root = base / name; request.home = base / (name + "-home");
    ensure_private_directory(request.root, true); ensure_private_directory(request.home, true);
    write(request.root / "README.md", "# Quota\nquotaLimit owns the request quota.\n");
    write(request.root / "quota.cpp", "int quotaLimit() { return " + std::to_string(value) + "; }\n");
    request.profile_dir = profiles; request.profile_dir_explicit = true; request.command = "init";
    check(local_project(request).at("local_ready") == true, "initial preparation failed");
    return request;
}
void incremental_refresh(const fs::path& base, const fs::path& profiles) {
    namespace core = shin::context;
    auto request = project(base, profiles, "incremental", 17);
    const auto workspace = request.home / "projects" / digest(request.root.string());
    const auto cache = workspace / "observer/source-cache";
    core::RuntimeOptions options;
    options.root = request.root; options.out_root = workspace / "index";
    options.profile_dir = profiles; options.profile = core::make_profile("generic-source", profiles);
    const std::vector<std::string> queries{"quotaLimit", "TwinMarker", "newTrigger", "quotaTitle", "removedMarker",
                                            "Where is QuotaPanel used?"};
    // Model a verified directory and a different on-disk artifact. A single
    // bad length or digest must invalidate the entire pair before either pass.
    {
        const auto lock = core::lock_index_for_read(options.out_root);
        core::IncrementalSources segments(digest);
        const auto clean = core::generate_outputs(options.profile, options.root, nullptr, &segments);
        const auto facts = segments.fact_bytes, terms = segments.term_bytes;
        const auto facts_hash = segments.facts_sha256, terms_hash = segments.terms_sha256;
        segments.previous = std::move(segments.next);
        const auto probe = [&](const std::string& fact_hash, const std::string& term_hash, bool eligible) {
            segments.load_segments(options.out_root, facts, terms, fact_hash, term_hash);
            const auto generated = core::generate_outputs(options.profile, options.root, nullptr, &segments);
            check(generated.files == clean.files && (segments.reused_fact_rows > 0) == eligible,
                  "segment binding mismatch or incorrect clean fallback");
        };
        probe(facts_hash, terms_hash, true);
        probe(std::string(64, '0'), terms_hash, false);
        probe(facts_hash, std::string(64, '0'), false);
        ++segments.previous.begin()->second.facts.bytes;
        probe(facts_hash, terms_hash, false);
    }
    LocalRefreshWorker worker;
    const auto compare = [&](bool full = false) {
        const auto tick = current(worker, request);
        check(tick.value("rebuilt", false), "changed input did not publish");
        const auto& work = tick.at("refresh_work");
        check(work.at("source_cache_builds") == (full ? 1 : 0), "unexpected incremental cache fallback");
        check(work.at("validation_generation_runs") == 1 && work.at("validation_reuses").get<unsigned>() >= 2,
              "candidate validation lost its independent expectation");
        check(work.at("validation_verified_source_files").get<unsigned>() >= work.at("source_files").get<unsigned>(),
              "refresh omitted its closing source verification");
        if (full) {
            check(work.at("retained_source_segments") == 0 && work.at("reused_fact_segments") == 0 &&
                  work.at("copied_term_records") == 0 && work.at("candidate_reused_bytes") == 0 &&
                  work.at("candidate_reused_files") == 0 &&
                  work.at("publication_cloned_files") == 0 && work.at("validation_metadata_only_files") == 0,
                  "unsealed input enabled incremental validation or publication");
        }
        const auto expected = core::generate_outputs(options.profile, options.root);
        for (const auto& [path, bytes] : expected.files)
            check(read_text(options.out_root / path, 256U * 1024 * 1024, false) == bytes,
                  "incremental artifact differs from a clean generation");
        core::SourceDiscoveryIndex cached(options, cache), clean(options);
        const auto got = cached.query(options, queries), wanted = clean.query(options, queries);
        check(got.at("cache").at("status") == "restored", "unreadable cache hid behind an automatic rebuild");
        for (const auto* key : {"snapshot_id", "files", "source_bytes", "chunks", "fallback_chunks",
                                "indexed_text_bytes", "redacted_files"})
            check(got.at(key) == wanted.at(key), "incremental index counters differ from clean build");
        for (std::size_t n = 0; n < queries.size(); ++n)
            check(got.at("results")[n].at("candidates") == wanted.at("results")[n].at("candidates"),
                  "incremental ranking, ranges or scores differ from a clean build");
        return work;
    };
    const auto source = request.root / "quota.cpp";
    const auto timestamp = fs::last_write_time(source);
    write(source, "int quotaLimit() { return 18; }\n");
    fs::last_write_time(source, timestamp);
    auto work = compare();
    check(work.at("source_reused_files") == 1 && work.at("source_reused_extractions") == 1 &&
          work.at("source_reused_documents") == 1,
          "restored mtime hid changed content or dropped the unaffected file");
    const auto twins = "export const TwinMarker = 19;\n";
    write(request.root / "z.ts", twins);
    write(request.root / "a.ts", twins);
    write(request.root / "consumer.ts", "import { TwinMarker } from './m';\nexport const removedMarker = TwinMarker;\n");
    compare();
    write(request.root / "m.ts", twins);
    work = compare();
    check(work.at("source_reused_files") == 5, "inserting between equal scores reindexed unchanged sources");
    check(work.at("retained_source_segments").get<unsigned>() >= 3 &&
          work.at("reused_fact_segments").get<unsigned>() >= 2 &&
          work.at("reused_fact_rows").get<unsigned>() > 0 && work.at("reused_fact_bytes").get<unsigned>() > 0 &&
          work.at("remapped_fact_postings").get<unsigned>() > 0,
          "an insertion must keep unaffected slices and rebase their lexical references");
    fs::rename(request.root / "m.ts", request.root / "q.ts");
    fs::remove(request.root / "consumer.ts");
    compare();
    write(request.root / "a.ts", std::string(8000, ' ') + "export const newTrigger = 123;\n");
    write(request.root / "README.md", "# quotaTitle\n\n[limits](quota.cpp)\n");
    check(compare().at("source_reused_documents") == 0, "changed Markdown reused an old section");
    write(request.root / ".shinignore", "z.ts\n");
    compare();
    fs::remove(request.root / ".shinignore");
    compare();
    // A new owner marker invalidates the previously negative membership probe.
    write(request.root / "values.yaml", "quotaLimit: 1\n");
    compare();
    write(request.root / "Chart.yaml", "apiVersion: v2\nname: pilot\nversion: 1.0.0\n");
    work = compare();
    check(work.at("source_reused_extractions").get<unsigned>() < work.at("source_reused_files").get<unsigned>() &&
          work.at("retained_source_segments").get<unsigned>() < work.at("source_reused_files").get<unsigned>(),
          "a new owner did not invalidate dependent evidence");
    // Both positive and negative membership probes must survive segment
    // reuse. Adding another module with the same stem invalidates the site.
    const auto has_panel = [&]() {
        core::SourceDiscoveryIndex reader(options, cache);
        const auto hits = reader.query(options, {queries.back()}).at("results")[0].at("candidates");
        return !hits.empty() && hits[0].value("target_symbol", "") == "QuotaPanel" &&
               hits[0].value("jsx_consumer_files", 0) == 1;
    };
    write(request.root / "panel.tsx", "export default function QuotaPanel() { return <div />; }\n");
    write(request.root / "view.tsx", "import Panel from './panel';\nexport const view = <Panel />;\n");
    compare();
    check(has_panel(), "missing JSX default binding");
    write(request.root / "panel.jsx", "export default function OtherPanel() { return <div />; }\n");
    compare();
    check(!has_panel(), "ambiguous JSX module retained its prior binding");
    fs::remove(request.root / "panel.jsx");
    compare();
    check(has_panel(), "reused JSX declaration lost its original name");
    write(request.root / "view.tsx", "import Panel from './panel';\nexport const view = null;\n");
    compare();
    check(!has_panel(), "an import without a JSX site retained a usage");
    write(request.root / "tsconfig.json", R"({"compilerOptions":{"paths":{"kit":["./panel.tsx"]}}})");
    write(request.root / "view.tsx", "import Panel from 'kit';\nexport const view = <Panel />;\n");
    compare();
    check(has_panel(), "configuration alias missing");
    write(request.root / "other.tsx", "export default function OtherPanel() { return <div />; }\n");
    write(request.root / "tsconfig.json", R"({"compilerOptions":{"paths":{"kit":["./other.tsx"]}}})");
    compare();
    check(!has_panel(), "cached importer retained the old configuration");
    write(request.root / "barrel.ts", "export {default} from './panel';\n");
    write(request.root / "tsconfig.json", R"({"compilerOptions":{"paths":{"kit":["./barrel"]}}})");
    compare();
    check(has_panel(), "a forwarded export failed to rebind");
    write(request.root / "barrel.ts", "export {default} from './other';\n");
    compare();
    check(!has_panel(), "a changed re-export retained the old declaration");
    // A formerly visible line must also disappear from the old FTS postings.
    const auto token = "sk-" + std::string(64, 'Q');
    const auto style = request.root / "colors.css";
    write(style, "/* quotaLimit */\n.removedMarker { color: inherit; }\n");
    compare();
    write(style, "/* quotaLimit */\n.removedMarker { content: \"" + token + "\"; }\n");
    compare();
    {
        core::SourceDiscoveryIndex cached(options, cache);
        const auto result = cached.query(options, {"removedMarker"});
        check(result.at("redacted_files") == 1 && result.at("results")[0].at("candidates").empty(),
              "stale text from a hidden line survived the update");
    }
    // Change SQLite's user_version without damaging the database. A valid
    // SQLite file with the wrong digest must never supply extraction results.
    for (const auto& file : fs::directory_iterator(cache)) {
        if (file.path().extension() != ".sqlite") continue;
        check(read_text(file.path(), 1024 * 1024, false).find(token) == std::string::npos,
              "unredacted text leaked into the incremental cache");
        std::fstream stream(file.path(), std::ios::in | std::ios::out | std::ios::binary);
        stream.seekp(63); stream.put('A'); stream.close();
        check(!stream.fail(), "could not alter cache identity fixture");
    }
    write(source, "int quotaLimit() { return 19; }\n");
    check(compare(true).at("source_reused_extractions") == 0, "unbound prior cache supplied facts");
    // A damaged cache cannot supply facts or search rows for the next generation.
    for (const auto& file : fs::directory_iterator(cache))
        if (file.path().extension() == ".sqlite") write(file.path(), "damaged");
    write(source, "int quotaLimit() { return 20; }\n");
    work = compare(true);
    check(work.at("source_reused_extractions") == 0 && work.at("source_reused_files") == 0,
          "damaged image supplied incremental evidence");
    write(source, "int quotaLimit() { return 21; }\n");
    compare();

    // Change project membership in the middle of validation, then change
    // policy just before staging. Neither candidate may replace the head or
    // its receipt. A subsequent stable attempt must recover without repair.
    const auto race = [&](const char* stage, const fs::path& path, const std::string& bytes) {
        const auto head = options.out_root / core::kGeneratedDir / "manifest.json";
        const auto receipt = workspace / "qualification/state.json";
        const auto old_head = read_text(head, 1024 * 1024, false);
        const auto old_receipt = read_text(receipt, 256 * 1024, true);
        const auto stale = worker.execute(payload(request), [] { return false; });
        check(stale.value("phase", "") == "coalescing", "race fixture did not start with stale sources");
        auto frame = payload(request, stale.at("observation").at("worktree_id"));
        frame["diagnostics"] = true;
        bool injected = false;
        const auto result = worker.execute(frame, [] { return false; }, [&](const Json& progress) {
            if (!injected && progress.at("stage") == stage) {
                write(path, bytes);
                injected = true;
            }
        });
        check(injected && !result.value("rebuilt", false) && result.value("phase", "") != "current",
              "a moving generation was accepted");
        check(old_head == read_text(head, 1024 * 1024, false) && old_receipt == read_text(receipt, 256 * 1024, true),
              "superseded candidate replaced the published generation or receipt");
        compare();
    };
    write(source, "int quotaLimit() { return 22; }\n");
    race("validation-freshness", request.root / "arrived.ts", "export const newTrigger = 22;\n");
    write(source, "int quotaLimit() { return 23; }\n");
    race("publication", request.root / ".shinignore", "arrived.ts\n");

    // An edit after the swap must stop qualification and leave the prior receipt intact.
    const auto receipt = workspace / "qualification/state.json";
    const auto prior = read_text(receipt, 256 * 1024, true);
    write(source, "int quotaLimit() { return 24; }\n");
    const auto stale = worker.execute(payload(request), [] { return false; });
    auto refresh = payload(request, stale.at("observation").at("worktree_id"));
    refresh["diagnostics"] = true;
    bool changed = false;
    const auto rejected = worker.execute(refresh, [] { return false; }, [&](const Json& progress) {
        if (!changed && progress.at("stage") == "qualification") {
            write(source, "int quotaLimit() { return 25; }\n");
            changed = true;
        }
    });
    check(changed && rejected.value("phase", "") != "current" && !rejected.contains("live_qualification") &&
          prior == read_text(receipt, 256 * 1024, true), "post-swap edit acquired a qualification");
    compare(true);
}

void fresh_kit_rebuild(const LocalProjectRequest& request, const fs::path& cache) {
    const auto workspace = request.home / "projects" / digest(request.root.string());
    LocalRefreshWorker worker;
    const auto before = warm(worker, request);
    const std::string snapshot = before.contains("snapshot_id") ? before.at("snapshot_id") :
        before.at("observation").at("snapshot_id");
    check(current_index_generation(workspace, snapshot), "initial generation policy was not recorded");
    const auto sentinel = workspace / "retained-settings";
    write(sentinel, "keep project settings and history");
    const auto source = read_text(request.root / "quota.cpp", 4096, false);
    std::vector<fs::path> artifacts;
    const auto old_time = fs::file_time_type::clock::now() - std::chrono::hours(48);
    for (const auto& entry : fs::directory_iterator(cache)) {
        if (entry.path().extension() != ".sqlite") continue;
        fs::last_write_time(entry.path(), old_time);
        artifacts.push_back(entry.path());
    }
    check(!artifacts.empty(), "source cache fixture was not prepared");
    auto prior = index_generation_policy(workspace, snapshot);
    prior["kit_version"] = "0.0.0";
    write(workspace / "index-generation/state.json", prior.dump());
    auto read = request; read.command = "query"; read.query = "quotaLimit";
    try {
        const auto result = local_project(read);
        check(!result.value("ok", false) && !result.contains("source_context"),
            "a new kit delivered the previous kit's context before rebuilding");
    } catch (const Error& error) {
        check(error.code == "project-updating", "fresh generation hid an unrelated read failure");
    }
    const auto pending = worker.execute(payload(request), [] { return false; });
    check(pending.value("ok", false) && pending.value("phase", "") == "coalescing" && !hit(pending),
        "an earlier kit reused unchanged-source qualification");
    check(!current_index_generation(workspace, snapshot), "observation stamped an index without rebuilding it");
    const auto cancelled = worker.execute(payload(request), [] { return true; });
    check(!cancelled.value("ok", false) && !current_index_generation(workspace, snapshot),
        "cancelled generation stamped the old index");
    const auto rebuilt = current(worker, request);
    check(rebuilt.value("rebuilt", false) && rebuilt.at("snapshot_id") == snapshot,
        "a new kit must rebuild even a byte-identical publication");
    check(rebuilt.at("work_performed").at("full_generations").get<unsigned>() == 2,
        "bootstrap gates repeatedly regenerated the same expected index");
    check(rebuilt.at("refresh_work").at("validation_generation_runs") == 1 &&
        rebuilt.at("refresh_work").at("validation_reuses").get<unsigned>() >= 2,
        "bootstrap validation did not reuse one independently verified expectation");
    check(rebuilt.at("refresh_work").at("source_cache_builds") == 1,
        "bootstrap publication rebuilt its transferred reader cache");
    if (rebuilt.at("refresh_work").contains("candidate_reused_bytes")) {
        const auto& work = rebuilt.at("refresh_work");
        check(work.at("candidate_reused_bytes") == 0 && work.at("publication_cloned_files") == 0 &&
              work.at("validation_metadata_only_files") == 0, "new kit reused an old snapshot or validation");
    }
    check(current_index_generation(workspace, snapshot), "fresh generation policy was not committed");
    for (const auto& path : artifacts)
        check(fs::last_write_time(path) != old_time, "fresh generation reused an earlier reader cache");
    check(read_text(request.root / "quota.cpp", 4096, false) == source &&
        read_text(sentinel, 4096, false) == "keep project settings and history", "rebuild changed permanent inputs");
    const auto idle = warm(worker, request);
    check(hit(idle) && !idle.value("rebuilt", true), "fresh generation caused an endless rebuild loop");
    write(workspace / "index-generation/state.json", "{unfinished-derived-state");
    const auto repaired = current(worker, request);
    check(repaired.value("rebuilt", false) && current_index_generation(workspace, snapshot),
        "damaged derived generation state did not recover automatically");
    // A failed installation may have recorded its new generation before the
    // previous payload restored another index. Its kit label alone is not proof.
    auto rolled_back = index_generation_policy(workspace, "fnv1a64:0000000000000000");
    write(workspace / "index-generation/state.json", rolled_back.dump());
    check(current(worker, request).value("rebuilt", false) && current_index_generation(workspace, snapshot),
        "a generation receipt for another snapshot bypassed source reconstruction");
}
void descriptor_pressure(const fs::path& base, const fs::path& profiles) {
#ifdef __APPLE__
    // WatchRoot retains descriptors for ancestors, not just the selected roots.
    // Exercise one long-lived worker under launchd's ordinary 256-descriptor
    // soft limit. Tiny, deep projects reproduce pressure without a large corpus.
    auto deep = base;
    for (unsigned i = 0; i < 12; ++i) {
        deep /= "nested";
        ensure_private_directory(deep, true);
    }
    std::vector<LocalProjectRequest> projects;
    for (unsigned i = 0; i < 9; ++i)
        projects.push_back(project(deep, profiles, "scope-" + std::to_string(i), 100 + i));
    for (const auto& request : projects) {
        const auto workspace = request.home / "projects" / digest(request.root.string());
        check(local_refresh_monitor_roots({request.root, workspace / "index", workspace}) ==
              std::vector<fs::path>{deep}, "sibling stream planning depended on the launch environment");
    }
    struct Limit {
        rlimit saved{};
        Limit() {
            check(::getrlimit(RLIMIT_NOFILE, &saved) == 0, "cannot read descriptor limit");
            auto bounded = saved; bounded.rlim_cur = std::min<rlim_t>(saved.rlim_cur, 256);
            check(::setrlimit(RLIMIT_NOFILE, &bounded) == 0, "cannot bound descriptor limit");
        }
        ~Limit() { (void)::setrlimit(RLIMIT_NOFILE, &saved); }
    } limit;
    LocalRefreshWorker worker;
    unsigned reused = 0, dropped = 0;
    for (unsigned round = 0; round < 3; ++round) {
        for (const auto& request : projects) {
            const auto result = current(worker, request);
            check(result.at("observation").at("snapshot_current") == true,
                  "descriptor pressure bypassed source qualification");
            const auto work = result.value("refresh_work", Json::object());
            if (round > 0 && hit(result)) ++reused;
            if (work.value("idle_checkpoint_dropped", "") == "descriptor-budget" ||
                work.value("idle_checkpoint_miss", "") == "descriptor-budget") {
                ++dropped;
                check(!hit(result) && work.contains("idle_checkpoint_miss"), "descriptor refusal lost its miss reason");
            }
        }
    }
    // Shared streams may retain the complete working set under this limit.
    // Force real pressure separately rather than requiring redundant watches.
    {
        struct Pressure {
            std::vector<int> held;
            ~Pressure() { for (int fd : held) ::close(fd); }
        } pressure;
        pressure.held.reserve(256);
        while (local_refresh_descriptor_headroom(kRefreshActiveDescriptorReserve)) {
            const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            check(fd >= 0, "cannot create controlled descriptor pressure");
            pressure.held.push_back(fd);
        }
        const auto result = current(worker, projects.front());
        const auto work = result.value("refresh_work", Json::object());
        check(!hit(result) && work.value("idle_checkpoint_miss", "") == "descriptor-budget",
              "controlled pressure did not preserve the qualified fallback and miss reason");
        ++dropped;
    }
    (void)current(worker, projects.front());
    check(hit(current(worker, projects.front())), "checkpoint did not recover after descriptor release");
    std::cout << "checkpoint reuse under descriptor pressure: " << reused << "/18 warm visits, "
              << dropped << " retention refusals\n";
    check(reused >= 6, "overlapping native roots exhausted the unchanged checkpoint working set");
    check(dropped > 0, "descriptor pressure was not recorded");
    // Evicted optimization state must requalify real edits, not retain old proof.
    write(projects.front().root / "quota.cpp", "int quotaLimit() { return 909; }\n");
    const auto changed = worker.execute(payload(projects.front()), [] { return false; });
    check(!hit(changed), "resource eviction accepted stale qualification");
    (void)current(worker, projects.front());
#else
    (void)base; (void)profiles;
#endif
}
void qualification_progress(const LocalProjectRequest& request) {
    LocalRefreshWorker worker;
    auto frame = payload(request); frame["diagnostics"] = true;
    // A worker's first pass verifies qualification before admitting an idle
    // checkpoint. Capture the real progress protocol, including error boundaries.
    std::vector<std::string> stages;
    const auto result = worker.execute(frame, [] { return false; }, [&](const Json& progress) {
        stages.push_back(progress.at("stage"));
    });
    check(result.value("ok", false), "diagnostic qualification failed");
    for (const auto* stage : {"observation-snapshot", "observation-inventory", "observation-comparison",
                              "observation-stability", "qualification-cache", "qualification-snapshot", "qualification-generation",
                              "qualification-profile", "qualification-doctor"})
        check(std::find(stages.begin(), stages.end(), stage) != stages.end(), "qualification substage was not emitted");
    check(stages.size() <= 32, "qualification exceeded its progress frame bound");
    using namespace std::chrono_literals;
    const auto start = LocalRefreshDeadline::Clock::now();
    LocalRefreshDeadline budget(start);
    check(budget.observe("qualification-profile", 0, start), "qualification substage rejected by deadline");
    check(budget.observe("qualification-doctor", 59000, start + 59s), "genuine qualification progress was lost");
    check(!budget.expired(start + 61s), "a completed substage consumed the next substage's stall budget");
    check(budget.observe("qualification-doctor", 118000, start + 118s), "repeated stage heartbeat rejected");
    check(budget.expired(start + 119s), "repeated heartbeat extended a stalled qualification");
    LocalRefreshDeadline bounded(start);
    check(bounded.observe("qualification-profile", 0, start), "qualification stage rejected");
    check(!bounded.observe("/private/untrusted-stage", 1000, start + 1s), "arbitrary stage entered diagnostics");
    check(bounded.observe("qualification-doctor", 59000, start + 59s), "doctor stage rejected");
    check(bounded.observe("qualification-adoption", 118000, start + 118s), "adoption stage rejected");
    check(bounded.observe("qualification-ready", 177000, start + 177s), "full qualification stage rejected");
    check(bounded.expired(start + 180s), "substage progress escaped the operation deadline");
    LocalRefreshDeadline validation(start);
    check(validation.observe("validation-check", 0, start) &&
          validation.observe("validation-doctor", 58000, start + 58s) &&
          !validation.expired(start + 61s), "independent validation gates shared a stall deadline");
    check(validation.observe("validation-doctor", 70000, start + 70s) && validation.expired(start + 118s),
          "repeated doctor stage renewed its stall deadline");
}

void verified_handoff(const fs::path& base, const fs::path& profiles) {
    const auto request = project(base, profiles, "continuation", 39);
    const auto other = project(base, profiles, "different-scope", 39);
    auto fresh = [&](const LocalProjectRequest& input, const std::string& previous = "") {
        auto frame = payload(input);
        frame["diagnostics"] = true;
        if (!previous.empty()) frame["live_qualification"] = previous;
        LocalRefreshWorker replacement;
        return replacement.execute(frame, [] { return false; });
    };
    const auto first = fresh(request);
    const auto identity = first.at("live_qualification").get<std::string>();
    check(identity.size() == 64 && !first.at("refresh_work").at("live_checks_reused").get<bool>(),
          "first admission reused an unverified decision");
    const auto resumed = fresh(request, identity);
    check(resumed.at("refresh_work").at("live_checks_reused") == true && !hit(resumed),
          "replacement worker did not distinguish fresh byte verification from idle metadata");
    check(fresh(other, identity).at("refresh_work").at("live_checks_reused") == false,
          "another project used this scope's doctor decision");
    check(fresh(request, std::string(64, 'a')).at("refresh_work").at("live_checks_reused") == false,
          "an unrelated identity skipped doctor");
    check(!fresh(request, "/untrusted").value("ok", true), "invalid handoff identity was accepted");

    // A byte-identical file replacement changes the observed identity, even
    // with the old modification time. A different body must also stop retrieval.
    const auto source = request.root / "quota.cpp";
    const auto stamp = fs::last_write_time(source);
    fs::rename(source, base / "moved.cpp");
    write(source, "int quotaLimit() { return 39; }\n");
    fs::last_write_time(source, stamp);
    const auto replacement = fresh(request, identity);
    check(replacement.at("refresh_work").at("live_checks_reused") == false,
          "a replaced source reused the previous doctor decision");
    write(source, "int quotaLimit() { return 91; }\n");
    fs::last_write_time(source, stamp);
    const auto stale = fresh(request, replacement.at("live_qualification"));
    check(stale.at("phase") == "coalescing" && !stale.contains("live_qualification"),
          "a stale generation issued a live handoff");
    auto refresh = payload(request, stale.at("observation").at("worktree_id"));
    refresh["diagnostics"] = true;
    std::vector<std::string> stages;
    LocalRefreshWorker worker;
    const auto rebuilt = worker.execute(refresh, [] { return false; },
        [&](const Json& frame) { stages.push_back(frame.at("stage")); });
    check(rebuilt.value("rebuilt", false) && stages.size() <= 32, "candidate did not finish within progress bounds");
    const auto committed = rebuilt.at("live_qualification").get<std::string>();
    check(committed != identity && rebuilt.at("refresh_work").at("live_checks_reused") == false,
          "publication skipped live doctor or reused the old identity");
    auto reader = payload(request);
    reader.erase("worktree");
    reader["schema_version"] = "shin.local-resident.v1";
    const auto reused = [&](const std::string& hint) {
        reader["live_qualification"] = hint;
        const auto ready = LocalResidentWorker(reader).ready();
        return ready.at("preparation").at("live_checks_reused").get<bool>();
    };
    check(reused(committed) && !reused(identity), "reader did not bind the new publication exactly");
    const auto receipt = request.home / "projects" / digest(request.root.string()) / "qualification/state.json";
    auto state = parse_json(read_text(receipt, 256 * 1024, true));
    state["qualified_at_ms"] = state.at("qualified_at_ms").get<std::int64_t>() + 1;
    write(receipt, state.dump());
    check(!reused(committed), "a replaced receipt reused a superseded doctor decision");
    auto next = stages.begin();
    for (const auto* gate : {"validation-profile-check", "validation-check", "validation-doctor",
                            "validation-vacuum", "validation-freshness", "validation-generation", "publication"}) {
        next = std::find(next, stages.end(), gate);
        check(next != stages.end(), "missing or out-of-order validation progress");
        ++next;
    }
}

#ifndef _WIN32
void component_links(const fs::path& base) {
    namespace core = shin::context;
    const auto root = base / "path-fence";
    fs::create_directories(root / "nested");
    write(root / "nested/value", "normal");
    fs::create_directory_symlink("nested", root / "alias");
    fs::create_symlink("nested/value", root / "leaf");
    check(core::read_bounded_source_file(root, "nested/value", 6) == "normal", "ordinary path was refused");
    for (const auto* path : {"alias/value", "leaf", "../path-fence/nested/value"}) {
        bool refused = false;
        try { (void)core::read_execution_file(root, path, 6); }
        catch (const core::CliError& error) { refused = error.code() == "unsafe-execution-file"; }
        check(refused, "a linked or escaping path was read");
    }
}
#endif

void monitor_root_replacement(const fs::path& base, const fs::path& profiles) {
    auto request = project(base, profiles, "replaced-root", 31);
    LocalRefreshWorker worker; (void)warm(worker, request);
    const auto moved = base / "original-root";
    fs::rename(request.root, moved);
    ensure_private_directory(request.root, true);
    write(request.root / "README.md", read_text(moved / "README.md", 4096, false));
    write(request.root / "quota.cpp", read_text(moved / "quota.cpp", 4096, false));
    const auto refused = worker.execute(payload(request), [] { return false; });
    check(!refused.value("ok", false) && !hit(refused), "coalesced monitor admitted a replaced project root");
    fs::remove_all(request.root); fs::rename(moved, request.root);
    check(warm(worker, request).value("ok", false), "restored project root did not requalify");
}
void image_digest_is_fenced(const fs::path& base) {
    for (const bool retain : {false, true}) {
        const auto binary = base / (retain ? "cached-image-digest-fixture" : "one-shot-image-digest-fixture");
        const auto image_digest = [&] {
            return qualification_image_digest(binary, retain);
        };
        write(binary, "first-image");
        const auto original = image_digest();
        check(original == digest("first-image"), "executable digest did not match its content");
        const auto stamp = fs::last_write_time(binary);
        check(image_digest() == original, "unchanged executable digest drifted");
        write(binary, "other-image"); fs::last_write_time(binary, stamp);
        check(image_digest() == digest("other-image"), "restored-mtime image edit reused its hash");
        const auto replacement = base / "replacement-image";
        write(replacement, "first-image"); fs::last_write_time(replacement, stamp);
        fs::remove(binary); fs::rename(replacement, binary);
        check(image_digest() == original, "named image replacement retained an old digest");
        const auto before = shin::context::file_metadata(binary);
        const auto image = executing_image_identity();
        write(binary, "other-image"); fs::last_write_time(binary, stamp);
        bool refused = false;
        try { (void)qualification_image_read(binary, before, image, original); }
        catch (const Error& error) { refused = error.code == "qualification-engine-changed"; }
        check(refused, "a second image read accepted a changed file with restored mtime");
        const auto before_replacement = shin::context::file_metadata(binary);
        write(replacement, "other-image"); fs::last_write_time(replacement, stamp);
        fs::remove(binary); fs::rename(replacement, binary);
        refused = false;
        try { (void)qualification_image_read(binary, before_replacement, image, digest("other-image")); }
        catch (const Error& error) { refused = error.code == "qualification-engine-changed"; }
        check(refused, "a second image read accepted an equal-content file replacement");
    }
}
void image_digest_directory_events(const fs::path& base) {
#ifdef __APPLE__
    const auto directory = base / "image-directory-events";
    ensure_private_directory(directory, true);
    const auto binary = directory / "image";
    const std::string content(2 * 1024 * 1024, 'x');
    write(binary, content);
    const auto expected = digest(content);
    std::atomic<bool> failed{false};
    LocalChanges changes({directory}, [directory, binary](const fs::path& path, bool is_directory) {
        return path == binary || (path == directory && is_directory);
    });
    changes.flush();
    const auto before = changes.sequence();
    std::jthread writer([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            std::error_code error;
            fs::last_write_time(directory, fs::file_time_type::clock::now(), error);
            if (error) { failed = true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    // The event delivery bound is independent of disk/hash throughput.
    // Exercise all 24 full reads while the invalidating writer is running.
    for (int reads = 0; reads < 24; ++reads) {
        check(qualification_image_digest(binary, true) == expected,
              "directory events changed an unchanged executable digest");
        changes.flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    writer.request_stop(); writer.join();
    changes.flush();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (changes.sequence() == before && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        changes.flush();
    }
    check(!failed && changes.healthy() && changes.sequence() > before,
          "fixture did not deliver real directory invalidations");
    check(qualification_image_digest(binary, true) == expected,
          "the final directory invalidation changed the executable digest");
#else
    (void)base;
#endif
}
void canonical_authority(const fs::path& base, const fs::path& profiles) {
    namespace core = shin::context;
    LocalProjectRequest request; request.root = base / "canonical"; request.home = base / "canonical-home";
    const auto registry = base / "canonical-profiles", index = base / "canonical-index", state = base / "canonical-state";
    for (const auto& path : {request.root, request.home, registry, index, state}) ensure_private_directory(path, true);
    write(request.root / "README.md", "# Quota\n\nquotaLimit owns the request quota.\n");
    write(request.root / "quota.cpp", "int quotaLimit() { return 55; }\n");
    auto profile = parse_json(read_text(profiles / "generic-cpp.json", 1024 * 1024, false));
    profile["id"] = "idle-permanent"; profile["document"] = "shin-profile-idle-permanent";
    profile["rootFiles"] = Json::array({"README.md"});
    profile["optionalRootFiles"] = Json::array();
    profile["bootstrapOnly"] = false;
    profile["evalCases"] = Json::array({{{"id", "quota-doc"}, {"query", "request quota"},
        {"mustPaths", Json::array({"README.md"})}}});
    profile["packEvalCases"] = Json::array({{{"id", "quota-pack"},
        {"mustPaths", Json::array({"README.md"})}, {"expectedComplete", true},
        {"request", {{"schema_version", "shin.task-request.v1"}, {"request_id", "quota-pack"},
            {"task", {{"objective", "Locate the request quota."},
                {"must", Json::array({{{"id", "rule"}, {"query", "request quota"}}})}}},
            {"budget", {{"max_evidence_bytes", 8192}, {"max_records", 4},
                {"per_query_records", 4}, {"per_document_records", 2}}}}}}});
    const auto profile_file = registry / "idle-permanent.json";
    check(write_private_archive(profile_file, profile.dump()), "canonical profile write failed");
    const Json config{{"schema_version", "shin.observer-config.v2"}, {"observer_id", "idle-agent"},
        {"source_host_id", "idle-host"}, {"project_id", "idle-project"}, {"workspace_id", "idle-workspace"},
        {"root", request.root.string()}, {"profile", "idle-permanent"}, {"profile_dir", registry.string()},
        {"out_dir", index.string()}, {"state_dir", state.string()}, {"poll_interval_ms", 100},
        {"max_snapshot_bytes", 1024 * 1024}, {"max_file_bytes", 256 * 1024},
        {"outbox", {{"enabled", false}, {"max_entries", 64}, {"max_bytes", 128 * 1024}}}};
    const auto config_file = base / "canonical-config.json";
    check(write_private_archive(config_file, config.dump()), "canonical configuration write failed");
    core::RuntimeOptions options; options.root = request.root; options.out_root = index; options.profile_dir = registry;
    options.profile = core::make_profile("idle-permanent", registry);
    check(core::run_build(options) == 0, "canonical build failed");
    (void)run_observer(config_from_json(config, config_file), 1, [] { return false; });
    request.command = "attach"; request.observer_config = config_file; request.manage_index = true;
    check(local_project(request).at("canonical_ready") == true, "canonical attachment failed");
    LocalRefreshWorker worker;
    const auto initial = warm(worker, request);
    check(initial.at("canonical_ready") == true, "canonical checkpoint lost readiness");
    const auto workspace = request.home / "projects" / digest(request.root.string());
    fresh_kit_rebuild(request, workspace / "source-cache");
    (void)warm(worker, request);
    const auto receipt = workspace / "qualification/state.json", observer = state / "state.json";
    const auto saved_receipt = read_text(receipt, 256 * 1024, true), saved_observer = read_text(observer, 256 * 1024, true);
    const auto qualified_at = fs::last_write_time(receipt);
    check(hit(current(worker, request)) && read_text(receipt, 256 * 1024, true) == saved_receipt &&
        fs::last_write_time(receipt) == qualified_at, "idle check rewrote full qualification receipt");
    const auto source = request.root / "quota.cpp"; const auto stamp = fs::last_write_time(source);
    write(source, "int quotaLimit() { return 77; }\n"); fs::last_write_time(source, stamp);
    check(!hit(worker.execute(payload(request), [] { return false; })), "canonical same-metadata source edit was missed");
    const auto changed = warm(worker, request);
    check(changed.at("snapshot_id") != initial.at("snapshot_id"), "canonical source change was not published");
    const auto grant_file = workspace / "publication/state.json";
    auto grant = parse_json(read_text(grant_file, 256 * 1024, true));
    grant["pending_snapshot"] = grant.at("last_snapshot"); write(grant_file, grant.dump());
    check(!hit(current(worker, request)) &&
        parse_json(read_text(grant_file, 256 * 1024, true)).at("pending_snapshot") == "",
        "idle checkpoint bypassed pending publication reconciliation");
    (void)warm(worker, request);
    const auto baseline_file = workspace / "profile-revisions/state.json";
    const auto baseline = read_text(baseline_file, 256 * 1024, true);
    write(baseline_file, "{}");
    const auto invalid = worker.execute(payload(request), [] { return false; });
    check(!invalid.value("ok", false) && !hit(invalid) && invalid.at("error").at("code") == "profile-baseline-invalid",
        "idle checkpoint bypassed invalid approved-policy evidence");
    write(baseline_file, baseline); (void)warm(worker, request);
    const auto manifest = index / core::kGeneratedDir / "manifest.json";
    const auto original = read_text(manifest, 1024 * 1024, false), corrupt = "!" + original.substr(1);
    const auto manifest_stamp = fs::last_write_time(manifest);
    write(manifest, corrupt); fs::last_write_time(manifest, manifest_stamp);
    const auto corrupt_output = worker.execute(payload(request), [] { return false; });
    check(!hit(corrupt_output) && !corrupt_output.value("ok", false) &&
        corrupt_output.at("error").at("code") == "invalid-json" && !corrupt_output.contains("source_context"),
        "canonical manifest corruption lost its original refusal");
    write(manifest, original); (void)warm(worker, request);
    auto altered = profile; altered["sourceFactMaxFiles"] = profile.value("sourceFactMaxFiles", 1024) + 1;
    write(profile_file, altered.dump());
    const auto denied = worker.execute(payload(request), [] { return false; });
    check(!denied.value("ok", false) && denied.at("error").at("code") == "route-revision-conflict" && !hit(denied),
        "canonical checkpoint accepted a protected profile revision");
    write(profile_file, profile.dump()); (void)warm(worker, request);
    request.command = "refresh-release"; (void)local_project(request);
    const auto released = worker.execute(payload(request), [] { return false; });
    check(!hit(released) && released.value("refresh_authority", "") != "local-canonical", "revoked grant reused canonical authority");
    check(read_text(observer, 256 * 1024, true) == saved_observer, "canonical refresh mutated external Observer state");
}
void idle_and_scope_isolation(LocalRefreshWorker& worker, const LocalProjectRequest& first, const LocalProjectRequest& second) {
    const auto before = warm(worker, first);
    check(before.at("refresh_work").at("source_content_reverified") == false &&
        before.at("refresh_work").at("generated_content_reverified") == false, "idle path reverified corpus content");
    check(before.at("observation").at("content_reverified") == false && !before.at("rebuilt").get<bool>(), "idle path claimed a full audit");
    const auto other = warm(worker, second);
    check(other.at("index") != before.at("index"), "refresh scopes were mixed");
    const auto again = current(worker, first);
    check(hit(again) && again.at("observation").at("snapshot_id") == before.at("observation").at("snapshot_id"), "project switch lost its independent checkpoint");
    auto retry = payload(first);
    retry["requalify"] = true;
    const auto fresh = worker.execute(retry, [] { return false; });
    check(fresh.at("ok") && !hit(fresh) && fresh.at("observation").at("snapshot_current") == true,
          "a retry reused the failing project's old checkpoint");
    check(hit(current(worker, second)), "a retry withdrew a sibling checkpoint");
    check(hit(current(worker, first)), "a successful retry did not restore checkpoint eligibility");
    // The macOS stream may cover a shared ancestor, but another project's
    // source edits and file bursts must not invalidate this checkpoint.
    write(second.root / "quota.cpp", "int quotaLimit() { return 103; }\n");
    for (unsigned i = 0; i < 64; ++i)
        write(second.root / ("unrelated-" + std::to_string(i) + ".txt"), "unrelated output\n");
    check(hit(current(worker, first)), "unrelated subtree events invalidated a coalesced checkpoint");
}
void observation_failure_diagnostics(const fs::path& base, const fs::path& profiles) {
    namespace core = shin::context;
    const auto workspace = base / "missing-watch-scope" / "state";
    core::RuntimeOptions options;
    options.root = workspace.parent_path() / "project";
    options.out_root = workspace / "index";
    options.profile = core::make_profile("generic-source", profiles);
#ifdef __APPLE__
    const std::vector<fs::path> roots{options.root, options.out_root, workspace};
    check(local_refresh_monitor_roots(roots) == std::vector<fs::path>{workspace.parent_path()},
        "ordinary observer did not share a native ancestor");
    check(local_refresh_monitor_roots(roots, true) == std::vector<fs::path>{options.root, workspace},
        "scoped recovery watches an unrelated ancestor or duplicates the workspace");
    const auto project = base / "repos/app", data = base / "state/ce/projects/id";
    check(local_refresh_monitor_roots({project, data / "index", data}) ==
          std::vector<fs::path>{project.parent_path(), data.parent_path()}, "shared home watch covered unrelated activity");
    check(local_refresh_monitor_roots({base / "app", data}) ==
          std::vector<fs::path>{base / "app", data.parent_path()}, "direct child expanded observation to the entire home");
    check(local_refresh_monitor_roots({"/Volumes/sources/repo", "/Data/local/state/id/index", "/Data/local/state/id"}) ==
          std::vector<fs::path>{"/Data/local/state/id", "/Volumes/sources/repo"}, "separate trees expanded to a volume watch");
    for (const auto* parent : {"/Users/example", "/Volumes/sources"}) {
        const fs::path container(parent);
        const auto state = container / "state/projects/id";
        check(local_refresh_monitor_roots({container / "source", state / "index", state}) ==
              std::vector<fs::path>{container / "source", state.parent_path()},
              "shared stream covered a home directory or mounted volume");
    }
#endif
    LocalRefreshSession session;
    Json cached;
    check(!session.reuse(options, workspace, "unavailable-observation", cached),
        "unavailable native observation reused qualification");
    check(std::string_view(session.take_miss_reason()) == "observation-unavailable" &&
        session.take_observation_failure() == "native-setup-failed",
        "refresh omitted the safe reason for native failure");
}
void checkpoint_eviction(LocalRefreshWorker& worker, const LocalProjectRequest& request) {
    (void)warm(worker, request);
    for (unsigned scope = 0; scope < 16; ++scope) {
        auto unbound = payload(request);
        unbound["root"] = (request.root.parent_path() / ("unbound-" + std::to_string(scope))).string();
        check(!worker.execute(unbound, [] { return false; }).value("ok", false), "unbound scope was admitted");
    }
    check(!hit(current(worker, request)), "bounded scope retention failed to evict old checkpoint");
    check(hit(warm(worker, request)), "evicted scope could not fully requalify");
}
void response_budget(const LocalProjectRequest& request) {
    namespace core = shin::context;
    LocalRefreshWorker cold; auto full = current(cold, request);
    const auto workspace = request.home / "projects" / digest(request.root.string());
    core::RuntimeOptions options; options.root = request.root; options.out_root = workspace / "index";
    options.profile_dir = request.profile_dir.value(); options.profile = core::make_profile("generic-source", options.profile_dir);
    LocalRefreshSession session; Json unused;
    check(!session.reuse(options, workspace, "response-budget", unused), "unqualified checkpoint was reused");
    full["fixture_padding"] = "";
    const auto bytes = full.dump(2).size() + 1;
    check(bytes < 65510, "unexpected fixture response size");
    full["fixture_padding"] = std::string(65510 - bytes, 'x');
    check(full.dump(2).size() + 1 == 65510, "response-boundary fixture drifted");
    {
        const auto lock = core::lock_index_for_read(options.out_root);
        options.generation_admission = core::GenerationAdmission::reuse(options, core::generation_fingerprint(options));
        check(options.generation_admission != nullptr, "fixture generation could not be admitted");
        options.generation_admission->verify_content(options);
        session.remember(options, full);
    }
    check(!session.reuse(options, workspace, "response-budget", unused) && session.weight() == 0,
        "idle diagnostics exceeded the original response budget");
}
void compact_metadata_and_reader_audit(const fs::path& base, const fs::path& profiles) {
    namespace core = shin::context;
    const auto request = project(base, profiles, "shared-source-observation", 37);
    const auto workspace = request.home / "projects" / digest(request.root.string());
    LocalRefreshWorker worker;
    const std::string sample = "/local/warehouse/v2/manifest";
    write(request.root / "quoted.cpp", "int orchardWitness() { return 27; }\nauto " +
        std::string("se") + "cret = client.fetch(\"" + sample + "\",\n                           3);\n" +
        "const char* address = \"" + sample + "\";\nint cedarWitness() { return 31; }\n");
    (void)warm(worker, request);
    core::RuntimeOptions options;
    options.root = request.root;
    options.out_root = workspace / "index";
    options.profile_dir = profiles;
    options.profile = core::make_profile("generic-source", profiles);
    const auto lock = core::lock_index_for_read(options.out_root);
    const auto ordinary = core::inspect_generated_kb_health(options, true);
    options.generation_admission = core::GenerationAdmission::reuse(
        options, core::generation_fingerprint(options), nullptr, {}, true);
    check(options.generation_admission != nullptr, "reader could not admit an unchanged qualified input");
    const auto* audit = options.generation_admission->doctor_source_audit(options);
    check(audit != nullptr, "reader did not capture a shared source audit");
    if (audit->scanned_files != 3 || audit->findings.size() != 1)
        throw std::runtime_error("shared source audit coverage: " + std::to_string(audit->scanned_files) +
            " files, " + std::to_string(audit->findings.size()) + " findings");
    const auto shared = core::inspect_generated_kb_health(options, true);
    check(ordinary.counts.secret_findings == 1 && ordinary.counts.redacted_files == 1 &&
        shared.counts.secret_findings == ordinary.counts.secret_findings &&
        shared.counts.redacted_files == ordinary.counts.redacted_files &&
        shared.counts.errors == ordinary.counts.errors, "shared source audit changed doctor verdict");
    check(std::any_of(shared.issues.begin(), shared.issues.end(), [](const auto& issue) {
        return issue.id == "source-redacted" && issue.path == "quoted.cpp" && issue.reason == "credential-assignment";
    }), "shared source audit changed the redaction diagnostic");
    options.generation_admission->verify_content(options);
    const auto compact = options.generation_admission->idle_checkpoint(digest);
    check(compact && compact->retained_bytes() < 8192, "small checkpoint retained unexpected metadata");
    compact->verify(options);
    // Check the actual disk fence independently of a delivered watcher event.
    write(options.root / "new.cpp", "int anotherMember() { return 19; }\n");
    try { compact->verify(options); }
    catch (const core::CliError& error) {
        check(error.code() == "generation-admission-changed", "compact checkpoint lost its membership fence");
        const auto changed = core::GenerationAdmission::reuse(
            options, options.generation_admission->fingerprint(), nullptr, {}, true);
        check(!changed, "reader reused a qualification for a different corpus");
        return;
    }
    throw std::runtime_error("compact checkpoint accepted a new file without watcher evidence");
}

void persistent_process_and_suspend_boundary(const LocalProjectRequest& request, const fs::path& base) {
    double slept = 0;
    const auto executable = base / "refresh-worker.exe";
    fs::copy_file(current_executable_path(), executable);
#ifdef __APPLE__
    for (const auto& entry : fs::directory_iterator(current_executable_path().parent_path())) {
        if (entry.path().extension() == ".dylib")
            fs::copy_file(entry.path(), base / entry.path().filename());
    }
#endif
#ifdef _WIN32
    fixture_private_acl(executable);
#endif
    LocalWorkerProcess child(executable, LocalWorkerRole::refresh,
        [&] { return std::optional<SleepSample>(SleepSample{slept, slept}); });
    const auto pid = child.process_id();
    const auto deadline = [] { return std::chrono::steady_clock::now() + std::chrono::seconds(10); };
    for (int turn = 0; turn < 4; ++turn) {
        if (turn == 3) slept = 500; // Idle sleep is not interruption of an active check.
        child.send(payload(request), deadline());
        const auto result = child.receive(deadline());
        check(result.value("ok", false) && result.value("phase", "") == "current", "persistent refresh failed");
        // The copied executable can require its own first qualification receipt.
        // That write invalidates the initial native epoch; the next full pass
        // establishes the unchanged checkpoint rather than ignoring the write.
        if (turn >= 2) check(hit(result), "same refresh process lost its checkpoint");
        check(child.process_id() == pid, "refresh changed process identity");
    }
    child.send(payload(request), deadline()); slept = 1000;
    try { (void)child.receive(deadline()); }
    catch (const Error& error) {
        check(error.code == "refresh-suspended", "wrong suspended-refresh refusal");
        child.stop(); return;
    }
    throw std::runtime_error("active refresh accepted a suspend discontinuity");
}
void source_and_membership_changes(LocalRefreshWorker& worker, LocalProjectRequest request) {
    const auto before = warm(worker, request); const auto source = request.root / "quota.cpp";
    const auto stamp = fs::last_write_time(source);
    write(source, "int quotaLimit() { return 91; }\n"); fs::last_write_time(source, stamp);
    const auto changed = worker.execute(payload(request), [] { return false; });
    check(!hit(changed), "same-size restored-mtime edit reused qualification");
    const auto after = warm(worker, request);
    check(after.at("observation").at("snapshot_id") != before.at("observation").at("snapshot_id"), "source edit did not publish fresh content");
    request.command = "query"; request.query = "quotaLimit";
    check(local_project(request).at("source_context").get<std::string>().find("return 91") != std::string::npos, "edited source is stale");
    write(request.root / "added.cpp", "int freshLimit() { return 500; }\n");
    check(!hit(worker.execute(payload(request), [] { return false; })), "new source was missed");
    const auto added = warm(worker, request);
    fs::remove(request.root / "added.cpp");
    check(!hit(worker.execute(payload(request), [] { return false; })), "deleted source was missed");
    check(warm(worker, request).at("observation").at("snapshot_id") != added.at("observation").at("snapshot_id"), "deleted source remained published");
}
void superseded_candidate_stops_before_validation(const fs::path& base, const fs::path& profiles,
                                                  const LocalProjectRequest& other) {
    auto request = project(base, profiles, "superseded-candidate", 14);
    LocalRefreshWorker worker;
    const auto previous = warm(worker, request).at("observation").at("snapshot_id");
    const auto other_checkpoint = warm(worker, other).at("observation").at("snapshot_id");
    const auto source = request.root / "quota.cpp";
    write(source, "int quotaLimit() { return 28; }\n");
    const auto pending = worker.execute(payload(request), [] { return false; });
    check(pending.value("phase", "") == "coalescing", "candidate was prepared before coalescing");

    auto changed = payload(request, pending.at("observation").at("worktree_id"));
    changed["diagnostics"] = true;
    bool injected = false;
    bool entered_validation = false;
    const auto result = worker.execute(changed, [] { return false; }, [&](const Json& frame) {
        const auto stage = frame.value("stage", "");
        if (stage == "candidate-build") {
            write(source, "int quotaLimit() { return 42; }\n");
            injected = true;
        }
        if (stage == "candidate-validation") entered_validation = true;
    });
    check(injected && !entered_validation, "source changed before the candidate was validated");
    check(!result.value("ok", false) && result.at("error").at("code") == "file-changed-during-verification",
        "superseded candidate did not report a source race");
    const auto unchanged = current(worker, other);
    check(hit(unchanged) && unchanged.at("observation").at("snapshot_id") == other_checkpoint,
        "superseded candidate discarded another scope's checkpoint");

    const auto workspace = request.home / "projects" / digest(request.root.string());
    const auto binding = parse_json(read_text(workspace / "state.json", 65536, true));
    check(binding.at("prepared_snapshot") == previous, "superseded candidate advanced the binding");
    check(current(worker, request).at("observation").at("snapshot_id") != previous,
        "new source did not qualify after cancellation");
    request.command = "query";
    request.query = "quotaLimit";
    check(local_project(request).at("source_context").get<std::string>().find("return 42") != std::string::npos,
        "refreshed context did not use the latest source");
}
void superseded_bootstrap_stops_before_regeneration(const fs::path& base, const fs::path& profiles) {
    namespace core = shin::context;
    auto request = project(base, profiles, "superseded-bootstrap", 23);
    LocalRefreshWorker worker;
    const auto previous = warm(worker, request);
    const auto manifest = fs::path(previous.at("index").get<std::string>()) / core::kGeneratedDir / "manifest.json";
    const auto previous_bytes = core::read_file(manifest);
    const auto source = request.root / "quota.cpp";
    write(source, "int quotaLimit() { return 46; }\n");
    const auto pending = worker.execute(payload(request), [] { return false; });
    check(pending.value("phase", "") == "coalescing", "candidate did not observe an edit");
    auto work = payload(request, pending.at("observation").at("worktree_id"));
    work["diagnostics"] = true;
    std::optional<std::uint64_t> generations;
    const auto result = worker.execute(work, [] { return false; }, [&](const Json& frame) {
        if (frame.value("stage", "") != "candidate-validation") return;
        generations = core::generation_execution_count();
        write(source, "int quotaLimit() { return 69; }\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    });
    check(generations && core::generation_execution_count() == *generations,
        "superseded bootstrap ran an independent generation");
    check(!result.value("ok", false) && result.at("error").at("code") == "file-changed-during-verification" &&
        core::read_file(manifest) == previous_bytes, "superseded bootstrap replaced the active index");
    check(current(worker, request).at("observation").at("snapshot_id") != previous.at("observation").at("snapshot_id"),
        "latest source did not qualify after validation cancellation");
}
void authority_and_output_changes(LocalRefreshWorker& worker, const LocalProjectRequest& request) {
    (void)warm(worker, request);
    const auto workspace = request.home / "projects" / digest(request.root.string());
    const auto config = workspace / "config/state.json"; const auto saved = read_text(config, 65536, true);
    auto changed = parse_json(saved); changed["unauthorized_extra"] = true; write(config, changed.dump());
    const auto denied = worker.execute(payload(request), [] { return false; });
    check(!denied.value("ok", false) && !hit(denied), "changed authority reused idle admission");
    write(config, saved); (void)warm(worker, request);
    const auto manifest = workspace / "index" / shin::context::kGeneratedDir / "manifest.json";
    const auto original = read_text(manifest, 1024 * 1024, false); const auto stamp = fs::last_write_time(manifest);
    auto corrupt = original; corrupt[0] = '!'; write(manifest, corrupt); fs::last_write_time(manifest, stamp);
    const auto refused = worker.execute(payload(request), [] { return false; });
    check(!hit(refused) && (!refused.value("ok", false) || refused.value("rebuilt", false)), "corrupt output was admitted from metadata");
    write(manifest, original); (void)warm(worker, request);
}
void lost_monitor_and_cancellation(LocalRefreshWorker& worker, const LocalProjectRequest& request) {
    (void)warm(worker, request); const auto moved = request.root.parent_path() / "temporarily-moved";
    fs::rename(request.root, moved); std::this_thread::sleep_for(std::chrono::milliseconds(150)); fs::rename(moved, request.root);
    check(!hit(worker.execute(payload(request), [] { return false; })), "lost native observation reused admission");
    (void)warm(worker, request);
    const auto cancelled = worker.execute(payload(request), [] { return true; });
    check(!cancelled.value("ok", false) && cancelled.at("error").at("code") == "refresh-stopped", "idle reuse ignored cancellation");
    check(!hit(current(worker, request)), "cancelled checkpoint survived");
}
}
int main(int argc, char** argv) {
    std::string stage = "setup";
    try {
        if (argc == 2 && std::string_view(argv[1]) == "_refresh-worker") return shin::observer::local_refresh_worker();
        if (argc != 2 && argc != 3) return 2;
        Fixture fixture; const auto profiles = fs::canonical(fs::path(argv[1]));
        if (argc == 3 && std::string_view(argv[2]) == "--incremental") {
            stage = "incremental vs clean";
            incremental_refresh(fixture.path, profiles);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[2]) == "--metadata-audit") {
            stage = "compacted metadata and shared source audit";
            compact_metadata_and_reader_audit(fixture.path, profiles);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[2]) == "--descriptor-pressure") {
            descriptor_pressure(fixture.path, profiles);
            return 0;
        }
        stage = "image digest";
        image_digest_is_fenced(fixture.path);
        stage = "image directory events";
        image_digest_directory_events(fixture.path);
        if (argc == 3 && std::string_view(argv[2]) == "--image-digest") return 0;
        stage = "project setup";
        const auto first = project(fixture.path, profiles, "first", 17), second = project(fixture.path, profiles, "second", 99);
        stage = "qualification progress";
        qualification_progress(first);
        stage = "verified handoff";
        verified_handoff(fixture.path, profiles);
#ifndef _WIN32
        stage = "component links";
        component_links(fixture.path);
#endif
        stage = "monitor root replacement";
        monitor_root_replacement(fixture.path, profiles);
        stage = "persistent process";
        persistent_process_and_suspend_boundary(first, fixture.path);
        LocalRefreshWorker worker;
        stage = "idle scopes";
        idle_and_scope_isolation(worker, first, second);
        stage = "native observation diagnostics";
        observation_failure_diagnostics(fixture.path, profiles);
        stage = "fresh kit";
        fresh_kit_rebuild(first, first.home / "projects" / digest(first.root.string()) / "observer/source-cache");
        stage = "checkpoint eviction";
        checkpoint_eviction(worker, first);
        stage = "response budget";
        response_budget(first);
        stage = "source changes";
        source_and_membership_changes(worker, first);
        stage = "superseded candidate";
        superseded_candidate_stops_before_validation(fixture.path, profiles, second);
        stage = "superseded automatic validation";
        superseded_bootstrap_stops_before_regeneration(fixture.path, profiles);
        stage = "authority and output";
        authority_and_output_changes(worker, first);
        stage = "canonical authority";
        canonical_authority(fixture.path, profiles);
        stage = "monitor and cancellation";
        lost_monitor_and_cancellation(worker, first);
        stage = "descriptor pressure";
        descriptor_pressure(fixture.path, profiles);
        std::cout << "idle reuse, source/membership, authority/output, monitor loss and cancellation passed\n";
    } catch (const Error& error) { std::cerr << stage << ": " << error.code << ": " << error.what() << '\n'; return 1; }
    catch (const std::exception& error) { std::cerr << stage << ": " << error.what() << '\n'; return 1; }
}
