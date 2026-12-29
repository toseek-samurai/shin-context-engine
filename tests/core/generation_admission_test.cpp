#include "context_internal.h"
#include "generation_admission.h"
#include "validation_generation.h"
#include "incremental_sources.h"
#include "profile_policy.h"
#include "snapshot_verification.h"
#include "generated_io.h"

#include <chrono>
#ifdef __APPLE__
#include "project_leaf_macos.h"
#include <sys/clonefile.h>
#endif

namespace {
using namespace shin::context;

void expect(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
void write(const fs::path& path, const std::string& value) {
    fs::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << value;
    if (!stream) throw std::runtime_error("fixture write failed");
}
template<class Action> void refuses(Action action) {
    try { action(); }
    catch (const CliError&) { return; }
    throw std::runtime_error("changed generation accepted");
}

void scoped_worker_limit() {
    const auto normal = worker_count_for_items(64);
    try {
        ScopedWorkerLimit serial(1);
        ScopedWorkerLimit nested(8);
        expect(worker_count_for_items(64) == 1, "nested worker limit widened its parent");
        unsigned independent = 0;
        std::jthread reader([&] { independent = worker_count_for_items(64); });
        reader.join();
        expect(independent == normal, "background limit leaked into an independent reader");
        throw std::logic_error("end of refresh");
    } catch (const std::logic_error&) {}
    expect(worker_count_for_items(64) == normal, "failed refresh left a worker limit behind");
}

void staged_blocks(const fs::path& base) {
    fs::create_directories(base);
    const auto old = fs::canonical(base) / "staging-base", next = fs::canonical(base) / "staging-copy";
    const auto key = [](const char* name) { return (kGeneratedDir / name).generic_string(); };
    const auto block = std::string(65536, 'a');
    const std::map<std::string, std::string> prior{{key("same"), block}, {key("shrink"), block + "tail"},
        {key("grow"), "old"}, {key("replace"), block + block + "end"}, {key("empty"), "trim"}, {key("gone"), "gone"}};
    const std::map<std::string, std::string> wanted{{key("same"), block}, {key("shrink"), block},
        {key("grow"), "older"}, {key("replace"), block + std::string(65536, 'b') + "end"},
        {key("empty"), ""}, {key("new"), "created"}};
    shin::generated_io::publish_snapshot(old, kGeneratedDir, prior);
    const auto reuse = shin::generated_io::publish_snapshot_delta(next, kGeneratedDir, wanted, old);
    expect(!fs::exists(next / key("gone")), "removed artifact survived");
    for (const auto& [path, bytes] : wanted)
        expect(read_file(next / path) == bytes, "patched blocks differ from independent generation");
    expect(!fs::equivalent(next / key("same"), old / key("same")), "snapshot inode shared with active head");
    write(next / key("same"), "damage");
    for (const auto& [path, bytes] : prior)
        expect(read_file(old / path) == bytes, "writing the candidate mutated its base");
    expect(reuse.bytes <= 3 * block.size() + 3, "staging overcounted reused blocks");
#ifdef __APPLE__
    if (::clonefile((old / key("same")).c_str(), (old / "probe").c_str(), 0) == 0)
        expect(reuse.bytes == 3 * block.size() + 3 && reuse.files == 1, "available clones silently fell back");
#endif
    const auto fallback = shin::generated_io::publish_snapshot_delta(next, kGeneratedDir, wanted, base / "absent");
    expect(!fallback.bytes && !fallback.files && read_file(next / key("same")) == block,
           "missing clone source did not fall back to writing expected bytes");
}

void streamed_candidate(const RuntimeOptions& options, const GeneratedOutput& expected, const fs::path& candidate) {
    namespace io = shin::generated_io;
    const auto manifest = (kGeneratedDir / "manifest.json").generic_string();
    const std::map<std::string, std::string> previous{{manifest, "original"}};
    io::publish_snapshot(candidate, kGeneratedDir, previous);
    fs::path prepared;
    std::vector<std::string> order;
    const auto stage = [&](std::size_t fail_at) {
        order.clear();
        io::publish_staged_snapshot(candidate, kGeneratedDir, [&](const fs::path& directory) {
            prepared = directory;
            generate_candidate_files(options.profile, options.root, nullptr, {},
                [&](const std::string& path, const std::string& content) {
                    expect(read_file(candidate / manifest) == "original", "partial output escaped the private stage");
                    expect(expected.files.at(path) == content, "streamed bytes differ from ordinary generation");
                    if (order.size() == fail_at) throw std::length_error("test output budget");
                    io::stage_generated_file(directory, kGeneratedDir, path, content, candidate);
                    order.push_back(path);
                });
        });
    };
    for (const auto limit : {std::size_t{2}, expected.files.size() - 1}) {
        bool refused = false;
        try { stage(limit); }
        catch (const std::length_error&) { refused = true; }
        expect(refused && !fs::exists(prepared) && order.size() == limit &&
               !io::publication_in_progress(candidate) && read_file(candidate / manifest) == "original",
               "interrupted streaming left a partial index or lost its previous head");
    }
    stage(expected.files.size());
    expect(order.size() == expected.files.size() && order.back() == manifest &&
           std::set<std::string>(order.begin(), order.end()).size() == order.size(),
           "stream did not finish with one manifest after each distinct file");
    for (const auto& [path, content] : expected.files)
        expect(read_file(candidate / path) == content, "streamed candidate changed after staging");
}

#ifdef __APPLE__
void closing_directory(const fs::path& base, const fs::path& registry) {
    RuntimeOptions options;
    options.root = fs::canonical(base) / "closing-stamps";
    options.profile = make_profile("generic-source", registry);
    const auto dir = options.root / "src";
    for (int i = 0; i < 384; ++i) write(dir / ("part-" + std::to_string(i) + ".cc"), "1");
    write(dir / "guide.md", "# Topic\n");
    const auto live = observe_worktree_metadata(options);
    const auto& names = live.fact_paths;
    expect(names.size() == 385, "closing fixture lost a member");
    const auto device = apfs::local_device(options.root);
    apfs::DirectoryState before{};
    if (!device || !before.read(dir, *device)) return;

    // Change an unselected sibling after membership has been established.
    // Keep its length and mtime, and keep the writer open during the read.
    const auto last = options.root / names.back();
    const auto mtime = fs::last_write_time(last);
    std::fstream writer(last, std::ios::in | std::ios::out | std::ios::binary);
    writer << "2" << std::flush;
    expect(writer.good(), "closing writer failed");
    fs::last_write_time(last, mtime);
    apfs::ClosingStamps closing(options.root, names);
    for (const auto& name : names)
        expect(closing.next(name) == file_metadata(options.root / name), "closing stamp disagrees with stat");
    writer.close();
    const auto changed = observe_worktree_metadata(options);
    expect(changed.payload != live.payload && changed.payload == worktree_metadata_payload(observe_worktree(options)),
           "closing batch missed a sibling edit");

    // Prove the entire run before releasing even its first row.
    const auto first = names.front();
    const auto rejects = [&] {
        apfs::ClosingStamps incomplete(options.root, names);
        expect(!incomplete.next(first), "unverified directory supplied a closing stamp");
    };
    fs::rename(last, dir / "renamed.cc");
    rejects();
    fs::rename(dir / "renamed.cc", last);
    write(dir / ".extra", "excluded");
    rejects();
    expect(observe_worktree_metadata(options).payload == worktree_metadata_payload(observe_worktree(options)),
           "mixed directory changed the serial observation");
    fs::remove(dir / ".extra");
    fs::remove(last);
    fs::create_symlink(fs::path(first).filename(), last);
    rejects();
    fs::remove(last);
    fs::create_directory(last);
    rejects();

    // A name accepted relative to the outer project is hidden when the
    // directory itself becomes the project root. Both keys are absolute.
    const auto app = options.root / "apps" / "widget";
    write(app / ".positions", "layout");
    const auto outer = observe_worktree_metadata(options);
    expect(std::ranges::find(outer.fact_paths, "apps/widget/.positions") != outer.fact_paths.end(),
           "outer project did not classify its layout");
    options.root = app;
    expect(observe_worktree_metadata(options).fact_paths.empty(), "nested root inherited the outer filename policy");
}

void directory_attributes(const fs::path& base, const fs::path& registry) {
    const auto root = fs::canonical(base) / "directory-attributes";
    const auto target = root / "target.cc";
    write(target, "a");
    const auto device = apfs::local_device(root);
    if (!device) return;
    for (int i = 0; i < 400; ++i) write(root / ("file-" + std::to_string(i) + ".cc"), "x");
    fs::create_directory(root / "nested");
    std::ofstream updating(target, std::ios::binary | std::ios::app);
    updating << "later" << std::flush;
    expect(updating.good(), "cannot prepare a concurrent writer");
    apfs::DirectoryState before{};
    if (!before.read(root, *device)) return; // unsupported directory generation
    std::vector<apfs::Entry> entries;
    expect(apfs::enumerate(root, before, entries, {}) && entries.size() == 402, "incomplete APFS enumeration");
    for (const auto& entry : entries) {
        const auto absolute = root / entry.name;
        apfs::Entry named;
        expect(apfs::named_entry(absolute.native(), entry.name, *device, named, entry.directory()) &&
                   named.directory() == entry.directory(),
               "APFS entry name or type disagrees");
        if (entry.directory()) {
            expect(entry.name == "nested", "wrong APFS folder");
            expect(!entry.opening()->generation, "a bulk row supplied a named opening");
            const auto& captured = *named.opening();
            apfs::DirectoryState current{};
            expect(captured.generation && current.read(absolute, *device) &&
                   std::memcmp(&captured, &current, sizeof current) == 0,
                   "named child stamp differs from direct lookup");
            write(absolute / "later", "changed");
            expect(current.read(absolute, *device) && std::memcmp(&captured, &current, sizeof current) != 0,
                   "a new child did not invalidate the opening stamp");
            fs::remove(absolute / "later");
            fs::rename(absolute, root / "old-folder");
            fs::create_directory(absolute);
            expect(current.read(absolute, *device) && current.count == captured.count &&
                   current.file != captured.file, "same-count replacement kept the opening identity");
            fs::remove(absolute);
            fs::rename(root / "old-folder", absolute);
            apfs::Entry rejected;
            expect(!apfs::named_entry(absolute.native(), "Nested", *device, rejected, true) &&
                   !apfs::named_entry(target.native(), "target.cc", *device, rejected, true),
                   "a different spelling or file supplied a directory opening");
        } else {
            expect(named.file() == entry.file() && entry.file() == file_metadata(absolute), "APFS file stamp differs from stat");
        }
    }
    updating.close();
    expect(!apfs::named_entry(target.native(), "Target.cc", *device, entries.front()),
           "case-insensitive lookup accepted the wrong spelling");
    RuntimeOptions options;
    options.root = root;
    options.profile = make_profile("generic-source", registry);
    const auto expected = worktree_metadata_payload(observe_worktree(options));
    struct Cancelled {};
    unsigned checkpoints = 0;
    try {
        (void)apfs::enumerate(root, before, entries, [&] {
            if (++checkpoints == 3) throw Cancelled{};
        });
        throw std::runtime_error("partial directory batch survived cancellation");
    } catch (const Cancelled&) {}
    expect(observe_worktree_metadata(options).payload == expected,
           "cancelling a directory batch contaminated the next observation");
    fs::rename(target, root / "replacement.cc");
    expect(observe_worktree_metadata(options).payload != expected, "a wide directory rename went unnoticed");
    fs::rename(root / "replacement.cc", target);
    fs::create_symlink(target, root / "alias");
    expect(!apfs::enumerate(root, before, entries, {}), "an unexpected entry was accepted");
    expect(observe_worktree_metadata(options).payload == worktree_metadata_payload(observe_worktree(options)),
           "a symlink changed automatic membership");

    // The classification map can remember a file and an old descendant
    // at the same time. Two such hints cover only one directory entry.
    options.root = fs::canonical(base) / "replaced-kind";
    const auto item = options.root / "item";
    write(item, "a");
    (void)observe_worktree(options);
    fs::remove(item);
    write(item / "child.cc", "b");
    (void)observe_worktree(options);
    write(options.root / "extra.cc", "c");
    const auto updated = observe_worktree_metadata(options);
    expect(updated.fact_paths == std::vector<std::string>{"extra.cc", "item/child.cc"} &&
           updated.payload == worktree_metadata_payload(observe_worktree(options)),
           "stale file and directory hints displaced a new sibling");
}
#endif

void idle_membership(const fs::path& base, const fs::path& registry) {
    // No watcher is running. Compare the idle observation with a fresh
    // inventory after each edit, before the full scan can prime any new names.
    RuntimeOptions options;
    options.root = fs::canonical(base) / "idle-membership";
    options.profile = make_profile("generic-source", registry);
    const auto dir = options.root / "pkg" / "src";
    const auto file = dir / "main.js";
    write(file, "one\n");
    write(dir / "guide.md", "# Topic\n");
    write(dir / "opaque.dat", std::string("a\0b", 3));
    const auto observe = [&] {
        const auto idle = observe_worktree_metadata(options);
        const auto active = observe_interactive_worktree_metadata(options);
        const auto full = observe_worktree(options);
        expect(!idle.payload.empty() && idle.payload == worktree_metadata_payload(full) &&
               active.payload == idle.payload && active.fact_paths == idle.fact_paths,
               "idle selection differs from the full inventory");
        return idle;
    };
    const auto before = observe();
    expect(before.fact_paths.size() == 2 && observe().payload == before.payload, "unstable idle metadata");

    const auto stamp = fs::last_write_time(file);
    write(file, "two\n");
    fs::last_write_time(file, stamp);
    expect(observe().payload != before.payload, "same-length edit with restored mtime was missed");
    const auto binary = dir / "opaque.dat";
    const auto old = fs::last_write_time(binary);
    write(binary, "abc");
    fs::last_write_time(binary, old);
    expect(observe().fact_paths.size() == 3, "binary classification outlived a changed stamp");

    // A case-only rename can leave the old spelling resolvable.
    fs::rename(file, dir / "temporary");
    fs::rename(dir / "temporary", dir / "Main.js");
    const auto renamed = observe();
    expect(renamed.fact_paths.front() == "pkg/src/Main.js", "stale directory spelling");
    fs::rename(dir / "Main.js", dir / "other.js");
    expect(observe().payload != renamed.payload, "equal-count rename was missed");
    write(dir / "new.js", "new");
    expect(observe().fact_paths.size() == 4, "new member was missed");
    fs::remove(dir / "new.js");
    expect(observe().fact_paths.size() == 3, "deleted member was retained");
    write(dir / ".gitignore", "other.js\n");
    expect(observe().fact_paths.size() == 2, "new nested ignore rule was missed");
    write(options.root / ".shinignore", "!pkg/src/other.js\n");
    expect(observe().fact_paths.size() == 3, "explicit inclusion was missed");
    fs::remove(dir / ".gitignore");
    fs::remove(options.root / ".shinignore");
    const auto saved = dir / "other.js";
#ifndef _WIN32
    fs::remove(saved);
    fs::create_symlink(binary, saved);
    expect(observe().fact_paths.size() == 2, "symlink replaced a regular member");
    fs::remove(saved);
    write(saved, "original");
#endif
    const auto prior = observe();
    fs::rename(options.root, base / "previous-root");
    write(saved, "replaced");
    expect(observe().payload != prior.payload, "a replacement root inherited old members");
    for (int i = 0; i < 130; ++i) write(dir / ("entry-" + std::to_string(i)), "data");
    const auto populated = observe();
    unsigned calls = 0;
    const auto interrupted = observe_worktree_metadata(options, [&] {
        if (++calls == 2) write(saved, "changed during enumeration");
    });
    expect(calls >= 4 && interrupted.payload != populated.payload &&
           interrupted.payload == observe().payload, "checkpoint callback lost a concurrent change");
}

void interactive_membership(const fs::path& base, const fs::path& registry) {
    RuntimeOptions options;
    options.root = fs::canonical(base) / "interactive-membership";
    options.profile = make_profile("generic-source", registry);
    // Include a shared document, a split directory and a short final batch.
    const auto group = options.root / "src";
    write(group / "guide.md", "# Guide\n");
    for (int i = 0; i < 4100; ++i) write(group / ("unit-" + std::to_string(10000 + i) + ".ts"), "one");
    const auto compare = [&] {
        const auto active = observe_interactive_worktree_metadata(options);
        const auto idle = observe_worktree_metadata(options);
        expect(!active.payload.empty() && active.fact_paths == idle.fact_paths && active.payload == idle.payload &&
               active.payload == worktree_metadata_payload(observe_worktree(options)),
               "interactive metadata lost a path, role or stamp");
        return active;
    };
    const auto initial = compare();
    expect(initial.fact_paths.size() == 4101, "interactive fixture was capped");
    struct Yield {};
    unsigned checkpoints = 0;
    const auto owner = std::this_thread::get_id();
    try {
        (void)observe_interactive_worktree_metadata(options, [&] {
            expect(std::this_thread::get_id() == owner, "a helper ran the scheduling callback");
            if (++checkpoints == 2) throw Yield{};
        });
        throw std::runtime_error("a yielded walk returned provisional metadata");
    } catch (const Yield&) {}
    expect(checkpoints == 2 && compare().payload == initial.payload, "a cancelled walk changed the next observation");
    {
        ScopedWorkerLimit serial(1);
        expect(observe_interactive_worktree_metadata(options).payload == initial.payload,
               "single-worker observations differ");
    }
    for (const auto i : {2047, 2048, 4095, 4096, 4100}) {
        const auto path = options.root / initial.fact_paths[i];
        const auto stamp = fs::last_write_time(path);
        write(path, "two");
        fs::last_write_time(path, stamp);
    }
    expect(compare().payload != initial.payload, "same-sized edits at worker boundaries were missed");
    write(group / ".gitignore", "unit-14099.ts\n");
    expect(compare().fact_paths.size() == 4100, "a late exclusion was lost");
    fs::rename(group / "guide.md", group / "guide.ts");
    expect(compare().fact_paths.front() == "src/guide.ts", "role change retained the old document");
}

void closing_profile_check(const fs::path& base, const fs::path& registry) {
    RuntimeOptions options;
    options.root = base / "closing-policy";
    options.profile_dir = registry;
    options.profile = make_profile("generic-source", registry);
    fs::create_directories(options.root);
    const auto check = [&](const WorktreeInventory& seen) {
        const auto combined = validate_profile_at_close(options, seen);
        const auto separate = validate_profile(options, true);
        expect(combined.strict && combined.counts.errors == separate.counts.errors &&
               combined.counts.warnings == separate.counts.warnings &&
               combined.issues.size() == separate.issues.size(), "closing inventory changed the policy result");
        for (std::size_t i = 0; i < combined.issues.size(); ++i)
            expect(combined.issues[i].id == separate.issues[i].id &&
                   combined.issues[i].path == separate.issues[i].path, "closing inventory hid a policy issue");
        return combined;
    };
    const auto empty = observe_worktree(options);
    expect(check(empty).counts.warnings != 0, "empty automatic project lost its warning");
    const auto source = options.root / "sample.ts";
    write(source, "export const value = 1;\n");
    refuses([&] { (void)validate_profile_at_close(options, empty); });
    const auto seen = observe_worktree(options);
    expect(!check(seen).counts.warnings, "valid automatic source was not recognized");
    options.profile.source_fact_extractors.clear();
    expect(check(seen).counts.errors != 0, "a nonempty inventory bypassed an invalid extractor policy");
    options.profile = make_profile("generic-source", registry);
    const auto stamp = fs::last_write_time(source);
    write(options.root / "new.ts", "export const value = 2;\n");
    fs::remove(source);
    fs::rename(options.root / "new.ts", source);
    fs::last_write_time(source, stamp);
    refuses([&] { (void)validate_profile_at_close(options, seen); });
    const auto updated = observe_worktree(options);
    write(options.root / ".gitignore", "unrelated.ts\n");
    refuses([&] { (void)validate_profile_at_close(options, updated); });
    const auto rebound = observe_worktree(options);
    fs::remove(source);
    refuses([&] { (void)validate_profile_at_close(options, rebound); });
}

void automatic_audit(const fs::path& base, const fs::path& registry) {
    RuntimeOptions options;
    options.root = base / "automatic";
    options.profile = make_profile("generic-source", registry);
    const auto fixture = "sk-" + std::string(64, 'Q');
    write(options.root / "z-last.js", "export const sample = 7;\n");
    write(options.root / "a-first.js", "const fixture = '" + fixture + "';\n");
    write(options.root / "README.md", "# Example\n");
    write(options.root / "excluded.data", std::string("\0\1", 2));

    const auto expected = observe_worktree(options);
    DoctorSourceAudit audit;
    const auto observed = observe_worktree(options, &audit, [] { return true; });
    expect(observed.source_facts == expected.source_facts && observed.documents == expected.documents &&
           observed.exclusions.revision == expected.exclusions.revision &&
           observed.exclusions.directories == expected.exclusions.directories &&
           audit.scanned_files == 3 && observed.source_facts.contains("a-first.js"),
           "shared text observation keeps the exact inventory and audited source binding");

    // Interleaved, overlapping and trailing entries stay in path order.
    // The closing hash pass borrows the original records until its join.
    WorktreeInventory mixed;
    for (const auto* path : {"a", "c", "e"}) mixed.documents[path] = {};
    for (const auto* path : {"b", "c", "d"}) mixed.source_facts[path] = {};
    std::string paths;
    mixed.for_each_file([&](const auto& entry, const WorktreeSourceState* other) {
        paths += entry.first;
        const auto& files = mixed.source_facts.contains(entry.first) ? mixed.source_facts : mixed.documents;
        expect(&entry.second == &files.at(entry.first) &&
               other == (entry.first == "c" ? &mixed.documents.at("c") : nullptr),
               "inventory union lost the source or document expectation");
    });
    expect(paths == "abcde", "inventory union duplicated or skipped a path");

    // A file can belong to both selections. Neither expectation may
    // shadow a missing or changed stamp in the other one.
    for (bool document : {false, true}) {
        auto inconsistent = observed;
        auto& record = (document ? inconsistent.documents : inconsistent.source_facts).at("README.md");
        ++record.metadata.byte_count;
        refuses([&] { require_worktree_metadata_stable(options, inconsistent); });
        record.metadata = observed.documents.at("README.md").metadata;
        record.has_metadata = false;
        refuses([&] { require_worktree_metadata_stable(options, inconsistent); });
    }

    options.profile.source_fact_max_files = 2;
    const auto capped = observe_worktree(options);
    // A missing optional digest in the middle shifts every subsequent
    // ordinal. A synthetic tag suffices here, no sealed image is loaded.
    const auto tag = +[](const std::string& text) {
        return text.empty() ? std::string{} : std::string(40, 'x') + fnv1a64(text);
    };
    CandidateReads captured(tag);
    audit = {};
    const auto capped_audit = observe_worktree(options, &audit, {}, nullptr, &captured);
    expect(capped_audit.source_fact_capped_files == 1 && capped_audit.source_facts == capped.source_facts &&
           audit.scanned_files == 2 && capped_audit.source_facts.contains("a-first.js"),
           "a cap audits the same sorted selection regardless of discovery order");
    expect(!captured.find(options.root, "a-first.js"), "a capped walk exposed a partial staging table");

    // Cross both batch bounds, with a binary file and a large individual
    // read between small files. Cached classification must not skip the audit.
    options.profile.source_fact_max_files = 512;
    std::vector<std::string> flagged{"a-first.js"};
    for (int i = 0; i < 280; ++i) {
        const auto path = "batch/module-" + std::to_string(i) + ".js";
        if (i % 11 == 0) flagged.push_back(path);
        write(options.root / path, i % 11 == 0
            ? "const sample" + std::to_string(i) + " = '" + fixture + "';\n" : "value = 1\n");
    }
    std::sort(flagged.begin(), flagged.end());
    write(options.root / "batch/empty", "");
    write(options.root / "batch/large", std::string(530 * 1024, ' '));
    write(options.root / "batch/another.data", std::string("x\0", 2));
    struct Interrupted {};
    unsigned checkpoints = 0;
    try {
        (void)observe_worktree_metadata(options, [&] {
            if (++checkpoints == 2) throw Interrupted{};
        });
        throw std::runtime_error("interrupted observation returned a partial inventory");
    } catch (const Interrupted&) {}
    const auto metadata = observe_worktree_metadata(options);
    expect(metadata.fact_paths.size() == 285 && metadata.payload == worktree_metadata_payload(observe_worktree(options)),
           "interrupting a walk changed the next complete metadata observation");
    for (int attempt = 0; attempt < 2; ++attempt) {
        audit = {};
        const auto batched = observe_worktree(options, &audit, {}, nullptr, &captured);
        const auto ordinary = observe_worktree(options);
        expect(batched.source_facts == ordinary.source_facts && batched.documents == ordinary.documents &&
               batched.source_facts.size() == 285 && audit.scanned_files == 285,
               "batched observation lost a file or included binary data");
        for (const auto& path : flagged)
            expect(batched.source_facts.at(path).content_hash == fnv1a64(read_file(options.root / path)),
                   "batched observation lost an original source binding");
        const auto table = captured.take();
        expect(!captured.find(options.root, "README.md") && !table.find(options.root, "batch/empty", 2),
               "moved table or missing digest supplied an adjacent entry");
        std::size_t ordinal = 0;
        for (const auto& [path, file] : batched.source_facts) {
            const auto item = table.find(options.root, path, ordinal++);
            if (!file.byte_count) {
                expect(!item, "an absent digest was inferred from file order");
                continue;
            }
            expect(item && item->metadata == file.metadata && item->content_hash == file.content_hash &&
                   item->sha256 == std::string(40, 'x') + file.content_hash,
                   "packed digest or metadata crossed a file boundary");
        }
    }
    try {
        (void)observe_worktree(options, &audit, []() -> bool { throw Interrupted{}; }, nullptr, &captured);
        throw std::runtime_error("interrupted source handoff succeeded");
    } catch (const Interrupted&) {}
    expect(!captured.find(options.root, "a-first.js"), "interrupted handoff leaked a provisional digest");
}

void refresh_mismatch_evidence(const RuntimeOptions& options, const std::string& certificate) {
    // Inject the ambiguous parallel verifier failures through the existing
    // observation callback. The second inventory must use the real filesystem,
    // never that callback. No wall-clock race or diagnostic text matching.
    const auto extra = options.root / "concurrent.js";
    const auto selected = options.root / "src/value.js";
    enum class Fault { none, mismatch, mid_read, missing, denied, missing_output };
    auto fault = Fault::none;
    const auto admission = GenerationAdmission::reuse(options, certificate, nullptr, [&] {
        if (fault == Fault::none) return true;
        if (fault == Fault::mid_read) throw_file_changed_during_verification(selected);
        if (fault == Fault::missing || fault == Fault::missing_output || fault == Fault::denied)
            throw fs::filesystem_error("Injected open failure", fault == Fault::missing_output ?
                options.out_root / kGeneratedDir / "documents.jsonl" : selected,
                std::make_error_code(fault == Fault::denied ? std::errc::permission_denied :
                                     std::errc::no_such_file_or_directory));
        throw_index_error("generation-admission-changed", "Injected verifier mismatch.");
    });
    expect(bool(admission), "refresh evidence fixture was not admitted");
    admission->verify_refresh_content(options);
    const auto refusal = [&](const char* expected) {
        try { admission->verify_refresh_content(options); }
        catch (const CliError& error) {
            expect(error.code() == expected, "refresh inferred a source race without matching evidence");
            return;
        }
        throw std::runtime_error("failed refresh admitted a generation");
    };
    for (const auto kind : {Fault::mismatch, Fault::mid_read, Fault::missing}) {
        fault = kind;
        refusal("generation-admission-changed");
        write(extra, "export const concurrent = 1;\n");
        refusal("file-changed-during-verification");
        fs::remove(extra);
    }
    write(extra, "export const concurrent = 1;\n");
    for (const auto kind : {Fault::denied, Fault::missing_output}) {
        fault = kind;
        try { admission->verify_refresh_content(options); }
        catch (const fs::filesystem_error&) { continue; }
        throw std::runtime_error("source edit hid an unrelated filesystem error");
    }
    fs::remove(extra);
}

void streamed_link_checks(RuntimeOptions options, const fs::path& root, std::map<std::string, std::string> files) {
    options.out_root = root;
    const auto links = (kGeneratedDir / "links.jsonl").generic_string();
    const auto manifest = (kGeneratedDir / "manifest.json").generic_string();
    const auto link = [](const std::string& kind, const std::string& path) {
        return Json{{"path", "README.md"}, {"line", 1}, {"kind", kind}, {"text", "label"},
                    {"target", path}, {"resolved_path", path}, {"status", "broken"}}.dump();
    };
    // Span multiple reads, including a split UTF-8 character, a delimiter
    // at a block boundary, a duplicate dependency and no final newline.
    constexpr std::size_t block = 64 * 1024;
    auto first = link("markdown-link", "missing-first");
    const auto label = first.find("label");
    first.replace(label, 5, std::string(block - 1 - label, 'a') + "\xc3\xa9" + std::string(block, 'b'));
    first.resize(3 * block - 1, ' ');
    const auto last = link("path-reference", "missing-last");
    files.at(links) = first + "\n" + link("markdown-link", "missing-first") + "\r\n" + last;
    auto description = parse_json_text(files.at(manifest), "fixture");
    description["row_counts"]["links"] = 3;
    for (auto& file : description.at("outputs")) if (file.at("path") == links) file["rows"] = 3;
    for (auto& file : description.at("generated_file_integrity").at("files")) {
        if (file.at("path") != links) continue;
        file["bytes"] = files.at(links).size();
        file["content_hash"] = fnv1a64(files.at(links));
    }
    files.at(manifest) = description.dump();
    shin::generated_io::publish_snapshot(root, kGeneratedDir, files);
    const auto lock = lock_index_for_read(root);
    const auto certificate = generation_fingerprint(options);
    auto snapshot = load_verified_snapshot(root);
    const auto proof = GenerationAdmission::reuse(options, certificate, &snapshot);
    expect(bool(proof), "split link records changed the generation identity");
    for (const auto* target : {"missing-first", "missing-last"}) {
        fs::create_directory(options.root / target);
        refuses([&] { proof->verify_content(options); });
        fs::remove(options.root / target);
        proof->verify_content(options);
    }
    // Replacing only the supplied digest must be rejected during the read,
    // even when the actual graph is syntactically valid and unchanged.
    snapshot.fingerprints.at(links).content_hash = fnv1a64("wrong graph");
    refuses([&] { GenerationAdmission::reuse(options, certificate, &snapshot); });
    for (const auto& invalid : {first + "\n\n" + last, first + "\n" + last.substr(0, last.size() - 1)}) {
        write(root / links, invalid);
        refuses([&] { (void)generation_fingerprint(options); });
    }
}

void pad_snapshot_artifacts(std::map<std::string, std::string>& files) {
    const auto manifest = (kGeneratedDir / "manifest.json").generic_string();
    auto description = parse_json_text(files.at(manifest), "fixture");
    constexpr auto size = static_cast<std::size_t>(kConcurrentSnapshotBytes);
    const auto facts = (kGeneratedDir / "facts.jsonl").generic_string();
    const auto docs = (kGeneratedDir / "documents.jsonl").generic_string();
    for (auto& entry : description.at("generated_file_integrity").at("files")) {
        const auto key = entry.at("path").get<std::string>();
        if (key != facts && key != docs) continue;
        auto& content = files.at(key);
        content.resize(key == facts ? size : size / 2, ' ');
        entry["bytes"] = content.size();
        entry["content_hash"] = fnv1a64(content);
    }
    files.at(manifest) = description.dump();
}

void refresh_snapshot_checks(RuntimeOptions options, const fs::path& root, std::map<std::string, std::string> files) {
    options.out_root = root;
    constexpr auto size = static_cast<std::size_t>(kConcurrentSnapshotBytes);
    const auto facts = (kGeneratedDir / "facts.jsonl").generic_string();
    const auto docs = (kGeneratedDir / "documents.jsonl").generic_string();
    pad_snapshot_artifacts(files);
    shin::generated_io::publish_snapshot(root, kGeneratedDir, files);
    std::uintmax_t bytes = 0;
    for (const auto& entry : files) bytes += entry.second.size();
    expect(bytes > size + size / 2, "large snapshot fixture missing artifacts");
    const auto ordered = load_verified_snapshot(root, bytes, size);
    const auto refresh = load_refresh_snapshot(root, bytes, size);
    expect(ordered.snapshot_id == refresh.snapshot_id && ordered.fingerprints.size() == refresh.fingerprints.size(),
           "refresh changed the verified snapshot");
    for (const auto& [path, value] : ordered.fingerprints) {
        const auto& actual = refresh.fingerprints.at(path);
        expect(value.metadata == actual.metadata && value.content_hash == actual.content_hash,
               "refresh bound an artifact to the wrong metadata or bytes");
    }
    refuses([&] { load_refresh_snapshot(root, bytes - 1, size); });
    refuses([&] { load_refresh_snapshot(root, bytes, size - 1); });
    const auto owner = std::this_thread::get_id();
    const auto allowance = worker_count_for_items(kRefreshSnapshotReaders);
    unsigned calls = 0;
    const auto audit = [&] {
        ++calls;
        expect(std::this_thread::get_id() == owner && worker_count_for_items(8) == 2,
               "overlapping audit left its owner or exceeded the shared budget");
    };
    refuses([&] { load_refresh_snapshot(root, bytes - 1, size, audit); });
    refuses([&] { load_refresh_snapshot(root, bytes, size - 1, audit); });
    {
        const ScopedWorkerLimit reduced(3);
        expect(load_refresh_snapshot(root, bytes, size, audit).snapshot_id == ordered.snapshot_id,
               "reduced reader allowance changed the snapshot");
    }
    expect(!calls, "a rejected or constrained snapshot started an early audit");
    const auto joint = load_refresh_snapshot(root, bytes, size, audit);
    expect(joint.snapshot_id == ordered.snapshot_id && joint.fingerprints.size() == ordered.fingerprints.size() &&
           calls == (allowance == kRefreshSnapshotReaders ? 1u : 0u),
           "joint snapshot verification did not honor the available slots");
    for (const auto& [path, value] : ordered.fingerprints) {
        const auto& actual = joint.fingerprints.at(path);
        expect(value.metadata == actual.metadata && value.content_hash == actual.content_hash,
               "joint verification lost an artifact or bound the wrong stamp");
    }
    if (calls) {
        bool cancelled = false;
        try {
            load_refresh_snapshot(root, bytes, size, [] { throw std::logic_error("cancel"); });
        } catch (const std::logic_error&) { cancelled = true; }
        expect(cancelled && worker_count_for_items(kRefreshSnapshotReaders) == allowance,
               "failed audit leaked its reader limit");
        refuses([&] { load_refresh_snapshot(root, bytes, size, [&] {
            write(root / kGeneratedDir / "extra-during-audit", "unexpected");
        }); });
        fs::remove(root / kGeneratedDir / "extra-during-audit");
    }
    {
        const auto lock = lock_index_for_read(root);
        const auto certificate = generation_fingerprint(options);
        refresh_mismatch_evidence(options, certificate);
        const auto proof = GenerationAdmission::reuse(options, certificate, &refresh);
        expect(proof && proof->verify_and_load_snapshot(options, bytes, size).snapshot_id == ordered.snapshot_id,
               "sharing the reader budget changed admission");
        const auto independent = GenerationAdmission::reuse(options, certificate);
        expect(independent && independent->fingerprint() == proof->fingerprint(),
               "parallel hashing changed the ordered admission identity");
        independent->verify_content(options);
        refuses([&] { proof->verify_and_load_snapshot(options, bytes - 1, size); });
        const ScopedWorkerLimit reduced(4);
        expect(proof->verify_and_load_snapshot(options, bytes, size).snapshot_id == ordered.snapshot_id,
               "reduced parallelism changed snapshot admission");
        const auto quiet = [&] {
            expect(std::this_thread::get_id() == owner, "source monitor left its owner thread");
            return true;
        };
        const auto reader = GenerationAdmission::reuse(options, certificate, &refresh, quiet, true);
        expect(bool(reader), "automatic reader refused the verified snapshot");
        std::unique_ptr<AuditedWorktree> live;
        const auto count = reader->verify_content_together(options, *proof, options, &live);
        expect(live && live->audit.scanned_files == live->inventory.source_facts.size() &&
               count == refresh.fingerprints.size() + live->inventory.source_facts.size(),
               "closing verification lost an input or output");
        auto altered = refresh;
        auto text = altered.manifest_content();
        text[0] = ' ';
        altered.manifest_bytes = std::make_shared<const std::string>(std::move(text));
        refuses([&] { GenerationAdmission::reuse(options, certificate, &altered, quiet, true); });
        refuses([&] { proof->verify_and_load_snapshot(options, bytes - 1, size); });
        refuses([&] { proof->verify_and_load_snapshot(options, bytes, size - 1); });
    }
    write(root / kGeneratedDir / "extra", "unexpected");
    refuses([&] { load_refresh_snapshot(root, bytes, size); });
    const auto before = calls;
    refuses([&] { load_refresh_snapshot(root, bytes, size, audit); });
    expect(calls == before, "audit ran before checking the complete output layout");
    fs::remove(root / kGeneratedDir / "extra");
    for (const auto& path : {facts, docs}) {
        const auto certificate = generation_fingerprint(options);
        const auto stamp = fs::last_write_time(root / path);
        auto damaged = files.at(path);
        damaged.back() = '!';
        write(root / path, damaged);
        fs::last_write_time(root / path, stamp);
        refuses([&] { load_refresh_snapshot(root, bytes, size); });
        refuses([&] { load_refresh_snapshot(root, bytes, size, audit); });
        expect(!GenerationAdmission::reuse(options, certificate),
               "large-file ordering skipped a same-length change in an artifact");
        write(root / path, files.at(path));
        expect(load_refresh_snapshot(root, bytes, size).snapshot_id == ordered.snapshot_id,
               "failed refresh contaminated a subsequent verification");
    }
}

void doctor_streams(RuntimeOptions options, const fs::path& root, const GeneratedOutput& output) {
    options.out_root = root;
    shin::generated_io::publish_snapshot(root, kGeneratedDir, output.files);
    const auto dir = root / kGeneratedDir;
    const auto fact = Json{{"id", "shared"}, {"path", "src/value.js"}, {"line", 1},
        {"evidence_kind", "reference-document"}, {"verification_level", "declared"},
        {"identifier_terms", Json::array({"value"})}}.dump();
    write(dir / "decisions.jsonl", fact + "\n");
    write(dir / "facts.jsonl", fact + "\n" + fact + std::string(kConcurrentSnapshotBytes, ' ') + "\n");
    write(dir / "terms.lex", "damaged");
    const auto lock = lock_index_for_read(root);
    options.validation_generation = std::make_shared<ValidationGeneration>(options);
    for (const unsigned limit : {1u, 2u}) {
        const ScopedWorkerLimit workers(limit);
        const auto report = inspect_generated_kb_health(options, true);
        expect(report.counts.duplicate_fact_ids == 1 && report.counts.facts == 2 &&
               report.counts.decisions == 1, "doctor mixed record namespaces or skipped a duplicate");
        const auto issue = [&](std::string_view id) {
            return std::find_if(report.issues.begin(), report.issues.end(), [&](const auto& row) { return row.id == id; });
        };
        const auto duplicate = issue("duplicate-fact-id");
        expect(duplicate != report.issues.end() && issue("invalid-compact-terms") < duplicate,
               "doctor lost or reordered simultaneous lexical and fact errors");
    }
}

void check_fact_prefix(const RuntimeOptions& options) {
    const auto paths = enumerate_source_fact_paths(options.profile, options.root);
    const auto expected = build_source_fact_rows(options.profile, options.root, paths);
    expect(!expected.rows.empty(), "missing fixture source facts");
    FactRow prefix;
    prefix.path = "README.md";
    prefix.id = "document-first";
    prefix.record_type = "document";
    const auto merged = build_source_fact_rows(options.profile, options.root, paths, nullptr, {prefix});
    expect(merged.rows.size() == expected.rows.size() + 1 && merged.rows.front() == prefix &&
           std::equal(expected.rows.begin(), expected.rows.end(), merged.rows.begin() + 1),
           "merging document rows changed the prefix or extracted facts");
    const auto empty = build_source_fact_rows(options.profile, options.root, {}, nullptr, {prefix});
    expect(empty.rows.size() == 1 && empty.rows.front() == prefix && empty.sources.empty(),
           "empty source set lost the document prefix");
}

void check_metadata_batches(RuntimeOptions options, const fs::path& directory) {
    options.root = directory;
    WorktreeInventory files;
    for (int i = 0; i < 520; ++i) {
        const auto name = "unit-" + std::to_string(1000 + i) + ".js";
        write(directory / name, "old");
        auto& state = files.source_facts[name];
        state.path = name;
        state.metadata = file_metadata(directory / name);
        state.has_metadata = true;
    }
    const auto last = files.source_facts.rbegin()->first;
    files.documents.emplace(last, files.source_facts.at(last));
    for (unsigned cap : {1u, 2u}) {
        ScopedWorkerLimit workers(cap);
        require_worktree_metadata_stable(options, files);
        auto stale = files;
        ++stale.documents.at(last).metadata.byte_count;
        refuses([&] { require_worktree_metadata_stable(options, stale); });
        stale = files;
        stale.source_facts.at(last).has_metadata = false;
        refuses([&] { require_worktree_metadata_stable(options, stale); });
    }
    // Exercise the large automatic transfer with both a serial worker and
    // the normal budget. Both ends must still enumerate the whole project.
    options.out_root = directory.parent_path() / "metadata-index";
    const auto generated = generate_outputs(options.profile, directory);
    shin::generated_io::publish_snapshot(options.out_root, kGeneratedDir, generated.files);
    const auto lock = lock_index_for_read(options.out_root);
    const auto proof = GenerationAdmission::reuse(options, generation_fingerprint(options));
    expect(bool(proof), "large automatic inventory could not be admitted");
    for (unsigned cap : {1u, kMaxVerificationReaders}) {
        ScopedWorkerLimit workers(cap);
        AdmissionTimings timing;
        const auto count = proof->verify_content_together(options, *proof, options, nullptr, &timing);
        expect(count == files.source_facts.size() + expected_generated_relative_files(options).size() &&
               timing.membership_walks == 2, "joint verification lost a file or a complete inventory walk");
    }
    // With generated files inside the project, use the native path table.
    // A joint pass must still verify the same sources and both output trees.
    auto nested = options;
    nested.out_root = directory / ".nested-index";
    shin::generated_io::publish_snapshot(nested.out_root, kGeneratedDir, generated.files);
    const auto nested_lock = lock_index_for_read(nested.out_root);
    const auto nested_proof = GenerationAdmission::reuse(nested, generation_fingerprint(nested));
    expect(nested_proof && proof->verify_content_together(options, *nested_proof, nested) ==
            files.source_facts.size() + 2 * expected_generated_relative_files(options).size(),
           "overlapping verification lost a source or an output");
    // Exercise the large-file scheduler, including a lower outer budget and
    // independent output trees. Both passes still fence the whole inventory.
    auto large = options, replica = options;
    large.out_root = directory.parent_path() / "large-candidate";
    replica.out_root = directory.parent_path() / "large-published";
    auto artifacts = generated.files;
    pad_snapshot_artifacts(artifacts);
    for (auto* project : {&large, &replica})
        shin::generated_io::publish_snapshot(project->out_root, kGeneratedDir, artifacts);
    const auto large_lock = lock_index_for_read(large.out_root);
    const auto replica_lock = lock_index_for_read(replica.out_root);
    const auto candidate = GenerationAdmission::reuse(large, generation_fingerprint(large));
    const auto published = GenerationAdmission::reuse(replica, generation_fingerprint(replica));
    expect(candidate && published, "could not admit the large transfer fixture");
    for (const unsigned cap : {1u, 3u, 4u, kMaxVerificationReaders}) {
        ScopedWorkerLimit limit(cap);
        AdmissionTimings timing;
        const auto count = candidate->verify_content_together(large, *published, replica, nullptr, &timing);
        expect(count == files.source_facts.size() + 2 * artifacts.size() && timing.membership_walks == 2,
               "transfer partition dropped a path or an inventory fence");
        if (worker_count_for_items(4) < 4) {
            expect(timing.mixed_read_ms > 0 && timing.source_read_ms == 0 && timing.artifact_read_ms == 0,
                   "a combined queue reported separate source and output timings");
        }
#ifdef __APPLE__
        else {
            expect(timing.mixed_read_ms == 0 && timing.source_read_ms > 0 && timing.artifact_read_ms > 0,
                   "separate transfer streams were not measured independently");
        }
#endif
    }
    const auto artifact = replica.out_root / kGeneratedDir / "facts.jsonl";
    const auto modified = fs::last_write_time(artifact);
    auto bytes = read_file(artifact);
    bytes.back() = '!';
    write(artifact, bytes);
    fs::last_write_time(artifact, modified);
    refuses([&] { candidate->verify_content_together(large, *published, replica); });
    const auto stamp = fs::last_write_time(directory / last);
    write(directory / last, "new");
    fs::last_write_time(directory / last, stamp);
    refuses([&] { proof->verify_content_together(options, *proof, options); });
    refuses([&] { candidate->verify_content_together(large, *candidate, large); });
    write(directory / last, "changed");
    refuses([&] { require_worktree_metadata_stable(options, files); });
}

// Independent, materialized JSON oracle for both the observer's worktree
// identity and the receipt that embeds it. This path is deliberately not fast.
Json reference_inventory(const RuntimeOptions& options, const WorktreeInventory& inventory) {
    Json rows = Json::array();
    const auto add = [&](const auto& sources, const char* scope) {
        for (const auto& [path, state] : sources)
            rows.push_back({{"scope", scope}, {"path", path}, {"status", state.status},
                {"content_hash", state.content_hash.empty() ? Json(nullptr) : Json(state.content_hash)},
                {"bytes", state.byte_count}});
    };
    add(inventory.documents, "document");
    add(inventory.source_facts, "source-fact");
    Json identity{{"profile", options.profile.id}, {"profile_config_hash", profile_config_hash(options.profile)},
        {"source_fact_candidate_files", inventory.source_fact_candidate_files},
        {"source_fact_capped_files", inventory.source_fact_capped_files}, {"sources", std::move(rows)}};
    if (!inventory.exclusions.revision.empty()) identity["project_exclusions"] = inventory.exclusions.revision;
    expect(worktree_id(options, inventory) == fnv1a64(identity.dump()), "worktree identity changed");
    return identity;
}

void check_identities(const RuntimeOptions& options, const std::string& certificate) {
    WorktreeInventory edge;
    reference_inventory(options, edge);
    edge.source_fact_candidate_files = 3;
    edge.source_fact_capped_files = 1;
    edge.documents["line\n\"quoted\".md"].byte_count = std::numeric_limits<std::uintmax_t>::max();
    edge.source_facts["line\n\"quoted\".md"].status = "skipped-large";
    edge.source_facts["a\\b/\xc3\xa9"].content_hash = "hash\tvalue";
    edge.exclusions.revision = "test";
    reference_inventory(options, edge);
    edge.source_facts["invalid-\xff"];
    try {
        (void)worktree_id(options, edge);
        throw std::runtime_error("invalid UTF-8 accepted in worktree identity");
    } catch (const Json::type_error&) {}

    Json outputs = Json::array();
    for (const auto& path : expected_generated_relative_files(options)) {
        const auto bytes = read_file(options.out_root / path);
        outputs.push_back({{"path", path}, {"bytes", bytes.size()}, {"hash", fnv1a64(bytes)}});
    }
    Json expected{{"policy", "generation-inputs-and-output-v1"},
        {"root", options.root.generic_string()}, {"out_root", options.out_root.generic_string()},
        {"generator", kGeneratorVersion}, {"inputs", reference_inventory(options, observe_worktree(options))},
        {"outputs", std::move(outputs)}, {"links", {{"target.bin", true}}}, {"retool", nullptr}};
    expect(fnv1a64(expected.dump()) == certificate, "generation receipt identity changed");

    // Even a matching certificate must not merge conflicting expectations
    // for a file that serves as both a document and a source of facts.
    auto conflict = std::make_unique<AuditedWorktree>();
    conflict->inventory = observe_worktree(options, &conflict->audit);
    auto& document = conflict->inventory.documents.at("README.md");
    expect(document.content_hash == conflict->inventory.source_facts.at("README.md").content_hash,
           "missing dual-role fixture");
    document.content_hash = fnv1a64("conflicting document");
    expected["inputs"] = reference_inventory(options, conflict->inventory);
    const auto snapshot = load_verified_snapshot(options.out_root);
    const auto inconsistent = GenerationAdmission::reuse(options, fnv1a64(expected.dump()), &snapshot,
                                                         {}, true, std::move(conflict));
    expect(bool(inconsistent), "conflict fixture did not reach byte verification");
    refuses([&] { inconsistent->verify_content(options); });
}

void pending_reader(const RuntimeOptions& options, const std::string& certificate) {
    const auto snapshot = load_verified_snapshot(options.out_root);
    const auto prepare = [&](bool* quiet = nullptr, bool incomplete = false) {
        auto input = std::make_unique<AuditedWorktree>();
        input->inventory = observe_worktree(options, &input->audit);
        if (incomplete) --input->audit.scanned_files;
        return GenerationAdmission::PendingReader(options, snapshot, [quiet] { return quiet && *quiet; },
                                                   std::move(input));
    };
    refuses([&] { (void)prepare(nullptr, true); });
    auto first = prepare();
    auto admitted = std::move(first).confirm(options, snapshot, certificate);
    expect(admitted && admitted->fingerprint() == certificate, "pending reader required a live watch");
    admitted->verify_content(options);
    expect(!std::move(first).confirm(options, snapshot, certificate), "pending reader admitted twice");
    auto wrong = prepare();
    expect(!std::move(wrong).confirm(options, snapshot, "other") &&
           !std::move(wrong).confirm(options, snapshot, certificate), "failed confirmation was replayed");
    auto replaced = snapshot;
    replaced.manifest_bytes = std::make_shared<const std::string>(snapshot.manifest_content());
    expect(!prepare().confirm(options, replaced, certificate), "a second manifest observation replaced the first");
    auto moved = options;
    moved.root /= "other";
    refuses([&] { (void)prepare().confirm(moved, snapshot, certificate); });

    bool quiet = true;
    auto interrupted = prepare(&quiet);
    quiet = false;
    write(options.root / "late.js", "export const edit = true;");
    refuses([&] { (void)std::move(interrupted).confirm(options, snapshot, certificate); });
    fs::remove(options.root / "late.js");
    quiet = true;
    auto changed = prepare(&quiet);
    const auto source = options.root / "src/value.js";
    const auto stamp = fs::last_write_time(source);
    const auto original = options.root.parent_path() / "saved-value.js";
    fs::rename(source, original);
    write(source, "export function value() { return 9; }\n");
    fs::last_write_time(source, stamp);
    refuses([&] { (void)std::move(changed).confirm(options, snapshot, certificate); });
    fs::remove(source);
    fs::rename(original, source);
}

void test(const fs::path& base, const fs::path& registry) {
    staged_blocks(base);
    RuntimeOptions options;
    options.root = base / "root";
    options.out_root = base / "index";
    options.profile_dir = base / "profiles";
    auto profile = parse_json_text(read_file(registry / "generic-source.json"), "fixture");
    profile["sourceExtensions"] = {".md"};
    profile["sourceFactRoots"] = {"."};
    profile["sourceFactExtensions"] = {".js", ".rsx"};
    write(options.profile_dir / "generic-source.json", profile.dump());
    options.profile = make_profile("generic-source", options.profile_dir);
    write(options.root / "README.md", "# Admission\n\n[linked](target.bin)\n");
    write(options.root / "target.bin", "present");
    write(options.root / "src/value.js", "export function value() { return 7; }\n");
    write(options.root / "apps/CRM/screen/main.rsx", "<App><Text id=\"label\" /></App>\n");
    check_fact_prefix(options);
    check_metadata_batches(options, base / "metadata");
    const auto output = generate_outputs(options.profile, options.root);
    streamed_candidate(options, output, base / "streamed-candidate");
    streamed_link_checks(options, base / "streamed-links", output.files);
    doctor_streams(options, base / "doctor-streams", output);
    refresh_snapshot_checks(options, base / "large-index", output.files);
    shin::generated_io::publish_snapshot(options.out_root, kGeneratedDir, output.files);
    const auto lock = lock_index_for_read(options.out_root);
    const auto certificate = generation_fingerprint(options);
    pending_reader(options, certificate);
    check_identities(options, certificate);
    expect(assess_index_freshness(options, true).current, "qualification must be exact");
    options.generation_admission = GenerationAdmission::reuse(options, certificate);
    expect(bool(options.generation_admission), "matching generation was not admitted");
    const auto proof = options.generation_admission;
    const auto count = generation_execution_count();
    expect(assess_index_freshness(options, true).current, "strict request refused");
    proof->verify_content(options);
    expect(count == generation_execution_count(), "reuse regenerated output");
    expect(!GenerationAdmission::reuse(options, "fnv1a64:0000000000000000"), "wrong receipt accepted");
    expect(run_check(options) == 0, "explicit check lost its audit");
    expect(run_vacuum(options, {"--strict"}) == 0, "explicit vacuum lost its audit");
    expect(generation_execution_count() == count + 2, "audit commands reused the receipt");

    const auto verified = load_verified_snapshot(options.out_root);
    {
        auto refresh = options;
        refresh.incremental_sources = std::make_shared<IncrementalSources>(
            [](const std::string& text) { return fnv1a64(text); });
        auto supplied = verified;
        const auto admission = GenerationAdmission::reuse(refresh, certificate, &supplied);
        expect(bool(admission), "refresh could not admit verified manifest bytes");
        auto replaced = supplied.manifest_content();
        replaced.back() = replaced.back() == ' ' ? '\n' : ' ';
        supplied.manifest_bytes = std::make_shared<const std::string>(std::move(replaced));
        // A matching ID and metadata cannot substitute for exact manifest bytes.
        refuses([&] { GenerationAdmission::reuse(refresh, certificate, &supplied); });
        AdmissionTimings timings;
        expect(admission->assess(refresh, &timings).current && timings.inputs_ms >= 0 &&
               timings.outputs_ms >= 0, "replacing a caller's snapshot altered the admitted generation");
        write(refresh.out_root / kGeneratedDir / "unexpected", "extra");
        refuses([&] { admission->assess(refresh, &timings); });
        fs::remove(refresh.out_root / kGeneratedDir / "unexpected");
    }
    auto reused = GenerationAdmission::reuse(options, certificate, &verified);
    expect(bool(reused) && reused->fingerprint() == proof->fingerprint(), "observed byte reuse changed admission");
    expect(reused->reused_output_files() == expected_generated_relative_files(options).size() &&
           reused->reused_output_bytes() > 0, "verified output byte reuse was not measured");
    reused->verify_content(options);
    int membership_checks = 0;
    auto observed_membership = GenerationAdmission::reuse(options, certificate, &verified,
        [&] { ++membership_checks; return true; });
    expect(observed_membership->assess(options).current && membership_checks > 0,
           "process-local observation did not participate in intermediate admission");
    // Even an erroneously unchanged event hint cannot waive the final complete
    // membership fence. The observation is never a publication certificate.
    write(options.root / "src/observed-new.js", "export const newMember = 1;\n");
    refuses([&] { observed_membership->verify_content(options); });
    fs::remove(options.root / "src/observed-new.js");
    auto unavailable_observation = GenerationAdmission::reuse(options, certificate, nullptr, [] { return false; });
    write(options.root / "src/observed-new.js", "export const newMember = 1;\n");
    refuses([&] { unavailable_observation->assess(options); });
    fs::remove(options.root / "src/observed-new.js");
    auto incomplete = verified; incomplete.fingerprints.erase(incomplete.fingerprints.begin());
    refuses([&] { GenerationAdmission::reuse(options, certificate, &incomplete); });
    auto foreign_snapshot = verified; foreign_snapshot.out_root = base / "foreign-index";
    refuses([&] { GenerationAdmission::reuse(options, certificate, &foreign_snapshot); });
    expect(!GenerationAdmission::reuse(options, "fnv1a64:0000000000000000", &verified), "wrong receipt reused observed bytes");
    RuntimeOptions destination = options;
    destination.out_root = base / "published";
    destination.generation_admission.reset();
    const auto manifest_key = (kGeneratedDir / "manifest.json").generic_string();
    auto previous = output.files;
    previous[manifest_key] = "previous publication";
    shin::generated_io::publish_snapshot(destination.out_root, kGeneratedDir, previous);
    {
        shin::generated_io::IndexLock writer(destination.out_root, shin::generated_io::LockMode::exclusive,
            shin::generated_io::LockTarget::writer);
        refuses([&] { proof->publish_staged_copy(options, destination, [&] {
            for (const auto& entry : fs::directory_iterator(destination.out_root / "docs/kb"))
                if (entry.path().filename().string().starts_with(".shin-context-stage."))
                    write(entry.path() / "manifest.json", "tampered publication");
        }, true); });
        expect(read_file(destination.out_root / manifest_key) == previous[manifest_key] &&
               !shin::generated_io::publication_in_progress(destination.out_root),
               "a changed staged copy replaced the preceding head");
        for (const auto& entry : fs::directory_iterator(destination.out_root / "docs/kb"))
            expect(!entry.path().filename().string().starts_with(".shin-context-stage."), "refused staging leaked");
        proof->publish_staged_copy(options, destination, [] {}, true);
        expect(!fs::equivalent(destination.out_root / manifest_key, options.out_root / manifest_key),
               "publication aliased candidate");
    }
    for (const auto& [path, bytes] : output.files)
        expect(read_file(destination.out_root / path) == bytes, "staged publication changed candidate bytes");
    const auto destination_lock = lock_index_for_read(destination.out_root);
    const auto before_copy = generation_execution_count();
    auto copy = proof->published_copy(options, destination);
    destination.generation_admission = copy;
    expect(assess_index_freshness(destination, true).current, "published copy not admitted");
    expect(copy->fingerprint() != proof->fingerprint(), "destination identity was not rebound");
    expect(generation_execution_count() == before_copy, "copy transfer regenerated output");
    std::set<fs::path> expected_files;
    const auto inventory = observe_worktree(options);
    proof->verify_observed_content(options, verified, inventory);
    constexpr auto budget = 4U * 1024 * 1024;
    const auto saved = proof->verify_and_load_snapshot(options, budget, budget);
    expect(saved.snapshot_id == verified.snapshot_id && saved.manifest_content() == verified.manifest_content(),
           "qualification did not verify the exact manifest");
    refuses([&] { proof->verify_and_load_snapshot(options, 16, budget); });
    refuses([&] { proof->verify_and_load_snapshot(options, budget, 16); });
    refuses([&] { proof->verify_observed_content(options, incomplete, inventory); });
    auto wrong = inventory;
    wrong.source_facts.begin()->second.content_hash = "wrong";
    refuses([&] { proof->verify_observed_content(options, verified, wrong); });
    wrong = inventory;
    wrong.exclusions.revision += "stale";
    refuses([&] { proof->verify_observed_content(options, verified, wrong); });
    auto wrong_bytes = verified;
    wrong_bytes.fingerprints.begin()->second.content_hash = "wrong";
    refuses([&] { proof->verify_observed_content(options, wrong_bytes, inventory); });
    for (const auto* members : {&inventory.documents, &inventory.source_facts})
        for (const auto& [path, state] : *members) {
            (void)state;
            expected_files.insert(options.root / path);
        }
    const auto source_files = expected_files.size();
    for (const auto& path : expected_generated_relative_files(options)) {
        expected_files.insert(options.out_root / path);
        expected_files.insert(destination.out_root / path);
    }
    expect(source_files > 0 && proof->verify_content_together(options, *copy, destination) == expected_files.size(),
           "joint verification must read shared sources once and both output trees");
    expect(proof->verify_content_together(options, *proof, options) ==
           source_files + expected_generated_relative_files(options).size(), "same closure was read twice");
    std::unique_ptr<AuditedWorktree> captured;
    AdmissionTimings audited;
    expect(observed_membership->verify_content_together(options, *copy, destination, &captured, &audited) ==
               expected_files.size() && captured && captured->inventory.source_facts == inventory.source_facts &&
               captured->inventory.documents == inventory.documents &&
               audited.membership_walks == 2 &&
               captured->audit.scanned_files == inventory.source_facts.size(),
           "closing audit omitted live sources or changed the joint byte count");
    copy->verify_observed_content(destination, load_verified_snapshot(destination.out_root), captured->inventory);
    AdmissionTimings unavailable;
    expect(unavailable_observation->verify_content_together(options, *copy, destination, &captured, &unavailable) ==
               expected_files.size() && !captured && unavailable.membership_walks == 2,
           "lost observation skipped an inventory or returned a reusable audit");
    bool checking = false;
    unsigned probes = 0;
    const auto interrupted = GenerationAdmission::reuse(options, certificate, &verified,
        [&] { return !checking || ++probes == 1; });
    checking = true;
    expect(interrupted->verify_content_together(options, *copy, destination, &captured) == expected_files.size() &&
           probes >= 2 && !captured, "a source watch lost during the byte pass handed off its audit");
    RuntimeOptions misbound = destination;
    misbound.out_root = base / "foreign-index";
    refuses([&] { proof->verify_content_together(options, *copy, misbound); });
    refuses([&] { copy->verify_content_together(misbound, *proof, options); });

    auto foreign_copy = destination;
    foreign_copy.root = base / "joint-foreign-root";
    fs::copy(options.root, foreign_copy.root, fs::copy_options::recursive);
    const auto foreign_proof = GenerationAdmission::reuse(foreign_copy, generation_fingerprint(foreign_copy));
    expect(foreign_proof && foreign_proof->assess(foreign_copy).current,
           "foreign fixture must be independently admitted");
    refuses([&] { proof->verify_content_together(options, *foreign_proof, foreign_copy); });

    // A shared read must retain every input and both output boundaries. Renew
    // admissions after restoring a fixture so metadata checks cannot mask gaps.
    const auto joint_negative = [&](auto mutate, auto restore) {
        const auto left = GenerationAdmission::reuse(options, certificate);
        const auto watched = GenerationAdmission::reuse(options, certificate, nullptr, [] { return true; });
        const auto right = left->published_copy(options, destination);
        mutate();
        refuses([&] { left->verify_content_together(options, *right, destination); });
        captured = std::make_unique<AuditedWorktree>();
        refuses([&] { left->verify_content_together(options, *right, destination, &captured); });
        expect(!captured, "failed joint verification left an observation behind");
        captured = std::make_unique<AuditedWorktree>();
        refuses([&] { watched->verify_content_together(options, *right, destination, &captured); });
        expect(!captured, "an unchanged event hint concealed a failed live audit");
        refuses([&] { left->published_copy(options, destination); });
        restore();
    };
    for (const auto& path : {options.root / "src/value.js",
                            options.out_root / kGeneratedDir / "documents.jsonl",
                            destination.out_root / kGeneratedDir / "documents.jsonl"}) {
        const auto bytes = read_file(path);
        const auto mtime = fs::last_write_time(path);
        auto edited = bytes; edited[0] = edited[0] == 'x' ? 'y' : 'x';
        joint_negative([&] { write(path, edited); fs::last_write_time(path, mtime); },
                       [&] { write(path, bytes); });
    }
    joint_negative([&] { write(options.root / "src/added.js", "export const x = 1;\n"); },
                   [&] { fs::remove(options.root / "src/added.js"); });
    joint_negative([&] { fs::create_directory(options.root / "new-rule-scope"); },
                   [&] { fs::remove(options.root / "new-rule-scope"); });
    joint_negative([&] { fs::remove(options.root / "target.bin"); },
                   [&] { write(options.root / "target.bin", "present"); });
    joint_negative([&] { write(options.root / "apps/CRM/metadata.json", "{}"); },
                   [&] { fs::remove(options.root / "apps/CRM/metadata.json"); });
    joint_negative([&] { write(destination.out_root / kGeneratedDir / "extra.json", "{}"); },
                   [&] { fs::remove(destination.out_root / kGeneratedDir / "extra.json"); });
    joint_negative([&] {
        auto edited = profile; edited["summary"] = "different policy";
        write(options.profile_dir / "generic-source.json", edited.dump());
    }, [&] { write(options.profile_dir / "generic-source.json", profile.dump()); });
    const auto copied_document = destination.out_root / kGeneratedDir / "documents.jsonl";
    const auto copied_bytes = read_file(copied_document);
    write(copied_document, copied_bytes + " ");
    refuses([&] { proof->published_copy(options, destination); });
    write(copied_document, copied_bytes);
    fs::remove(options.root / "target.bin");
    refuses([&] { proof->published_copy(options, destination); });
    write(options.root / "target.bin", "present");
    write(options.root / "apps/CRM/metadata.json", "{}");
    refuses([&] { proof->published_copy(options, destination); });
    fs::remove(options.root / "apps/CRM/metadata.json");
    RuntimeOptions different_root = destination;
    different_root.root = base / "foreign-root";
    fs::copy(options.root, different_root.root, fs::copy_options::recursive);
    refuses([&] { proof->published_copy(options, different_root); });

    const auto reuse_target = options.out_root / kGeneratedDir / "documents.jsonl";
    const auto reuse_bytes = read_file(reuse_target);
    const auto reuse_mtime = fs::last_write_time(reuse_target);
    auto changed_bytes = reuse_bytes; changed_bytes[0] = changed_bytes[0] == '{' ? '[' : '{';
    write(reuse_target, changed_bytes); fs::last_write_time(reuse_target, reuse_mtime);
    refuses([&] { GenerationAdmission::reuse(options, certificate, &verified); });
    refuses([&] { reused->verify_content(options); });
    write(reuse_target, reuse_bytes);
    const auto restored_snapshot = load_verified_snapshot(options.out_root);
    expect(bool(GenerationAdmission::reuse(options, certificate, &restored_snapshot)), "restored byte reuse refused");
    const auto reuse_source = options.root / "src/value.js";
    const auto reuse_source_bytes = read_file(reuse_source);
    write(reuse_source, "export function value() { return 9; }\n");
    expect(!GenerationAdmission::reuse(options, certificate, &restored_snapshot), "output observation bypassed live sources");
    write(reuse_source, reuse_source_bytes);

    // Direct byte verification still fences membership and non-content
    // dependencies; each negative starts from a newly valid admission.
    auto direct = GenerationAdmission::reuse(options, certificate);
    expect(bool(direct), "direct verification baseline missing");
    direct->verify_content(options);
    write(options.root / "src/new.js", "export const added = 1;\n");
    refuses([&] { direct->verify_content(options); });
    fs::remove(options.root / "src/new.js");
    direct = GenerationAdmission::reuse(options, certificate);
    fs::remove(options.root / "target.bin");
    refuses([&] { direct->verify_content(options); });
    write(options.root / "target.bin", "present");
    direct = GenerationAdmission::reuse(options, certificate);
    write(options.root / "apps/CRM/metadata.json", "{}");
    refuses([&] { direct->verify_content(options); });
    fs::remove(options.root / "apps/CRM/metadata.json");

    const auto source = options.root / "src/value.js";
    const auto original = read_file(source);
    const auto modified = fs::last_write_time(source);
    auto metadata_observed = GenerationAdmission::reuse(options, certificate, nullptr, [] { return true; });
    write(source, "export function value() { return 8; }\n");
    fs::last_write_time(source, modified);
    refuses([&] { metadata_observed->assess(options); });
    refuses([&] { metadata_observed->verify_content(options); });
    refuses([&] { proof->assess(options); });
    refuses([&] { proof->verify_content(options); });
    expect(!GenerationAdmission::reuse(options, certificate), "same-size source edit accepted");
    refuses([&] { proof->published_copy(options, destination); });
    write(source, original);
    expect(bool(GenerationAdmission::reuse(options, certificate)), "restored content cannot be readmitted");

    fs::remove(options.root / "target.bin");
    expect(!GenerationAdmission::reuse(options, certificate), "unindexed link target ignored");
    write(options.root / "target.bin", "present");

    write(options.root / "apps/CRM/metadata.json", "{}");
    expect(!GenerationAdmission::reuse(options, certificate), "unindexed Retool owner ignored");
    fs::remove(options.root / "apps/CRM/metadata.json");
    const auto layout = options.root / "apps/CRM/screen/.positions";
    fs::create_directory(layout);
    expect(bool(GenerationAdmission::reuse(options, certificate)), "empty layout has no selected evidence");
    write(layout / "panel.json", "{}");
    expect(!GenerationAdmission::reuse(options, certificate), "Retool layout input ignored");
    fs::remove(layout / "panel.json");
    fs::remove(layout);

    const auto extra = options.out_root / kGeneratedDir / "extra.json";
    write(extra, "{}");
    refuses([&] { GenerationAdmission::reuse(options, certificate); });
    fs::remove(extra);
    const auto artifact = options.out_root / kGeneratedDir / "documents.jsonl";
    const auto bytes = read_file(artifact);
    const auto artifact_time = fs::last_write_time(artifact);
    auto fresh = GenerationAdmission::reuse(options, certificate);
    write(artifact, bytes + " ");
    fs::last_write_time(artifact, artifact_time);
    refuses([&] { fresh->assess(options); });
    refuses([&] { fresh->verify_content(options); });
    expect(!GenerationAdmission::reuse(options, certificate), "output edit accepted");
    fs::remove(artifact);
    refuses([&] { GenerationAdmission::reuse(options, certificate); });
    fs::create_symlink(source, artifact);
    refuses([&] { GenerationAdmission::reuse(options, certificate); });
    fs::remove(artifact);
    write(artifact, bytes);

    const auto manifest_path = options.out_root / kGeneratedDir / "manifest.json";
    const auto manifest_bytes = read_file(manifest_path);
    auto manifest = parse_json_text(manifest_bytes, "fixture manifest");
    write(artifact, bytes + " ");
    for (auto& row : manifest["generated_file_integrity"]["files"]) {
        if (row["path"] == (kGeneratedDir / "documents.jsonl").generic_string()) {
            row["bytes"] = bytes.size() + 1;
            row["content_hash"] = fnv1a64(bytes + " ");
        }
    }
    write(manifest_path, manifest.dump());
    expect(!GenerationAdmission::reuse(options, certificate), "self-consistent forged output accepted");
    write(artifact, bytes);
    write(manifest_path, manifest_bytes);

    RuntimeOptions foreign = options;
    foreign.root = base / "other";
    refuses([&] { proof->assess(foreign); });
    refuses([&] { proof->verify_content(foreign); });
    profile["summary"] = "changed policy";
    write(options.profile_dir / "generic-source.json", profile.dump());
    refuses([&] { proof->assess(options); });
    refuses([&] { proof->published_copy(options, destination); });
    refuses([&] { proof->verify_content(options); });
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const auto base = std::filesystem::temp_directory_path() /
        ("generation-admission-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        scoped_worker_limit();
        test(base, argv[1]);
        closing_profile_check(base, argv[1]);
        automatic_audit(base, argv[1]);
#ifdef __APPLE__
        directory_attributes(base, argv[1]);
        closing_directory(base, argv[1]);
#endif
        idle_membership(base, argv[1]);
        interactive_membership(base, argv[1]);
        std::filesystem::remove_all(base);
        std::cout << "generation admission boundaries passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::error_code ignored;
        std::filesystem::remove_all(base, ignored);
        std::cerr << error.what() << '\n';
        return 1;
    }
}
