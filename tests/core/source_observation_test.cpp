#include "context_internal.h"
#include "worktree_state.h"
#include "project_files.h"
#ifdef __APPLE__
#include "snapshot_verification.h"
#endif

#include <chrono>
#include <future>
#include <ranges>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace shin::context {
namespace {

void expect(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error("source-observation: " + message);
}

class Fixture {
public:
    explicit Fixture(const fs::path& parent)
        : root(fs::absolute(parent / ("source-observation-" + std::to_string(
              std::chrono::steady_clock::now().time_since_epoch().count())))) {
        fs::create_directories(root / "src" / "nested");
        std::ofstream(root / "src" / "nested" / "picked.cpp") << "int picked;\n";
        std::ofstream(root / "src" / "nested" / "ignored.pending") << "temporary\n";
        std::ofstream(root / "src" / "ignored.txt") << "text\n";
    }
    ~Fixture() { std::error_code ec; fs::remove_all(root, ec); }
    fs::path root;
};

void enumeration_is_lexical_and_keeps_coverage(const fs::path& parent) {
    Fixture fixture(parent);
    Profile profile;
    profile.source_fact_roots = {"src"};
    profile.source_fact_extensions = {".cpp"};
    fs::create_directories(fixture.root / "docs");
    std::ofstream(fixture.root / "docs/guide.md") << "# Guide\n";
    profile.source_extensions = {".md"};
    expect(enumerate_source_paths(profile, fixture.root / ".") == enumerate_source_paths(profile, fixture.root),
           "lexical document inventory preserves equivalent root spelling");
    const SourceFactPathResult result = enumerate_source_fact_paths(profile, fixture.root);
    expect(result.paths == std::vector<std::string>{"src/nested/picked.cpp"},
           "only selected extension is inventoried");
    expect(result.candidate_file_count == 1 && result.capped_file_count == 0,
           "inventory counts remain complete");

    const fs::path outside = fixture.root.parent_path() / (fixture.root.filename().string() + "-outside");
    fs::create_directories(outside);
    std::ofstream(outside / "linked.cpp") << "int linked;\n";
    std::error_code symlink_ec;
    fs::create_directory_symlink(outside, fixture.root / "src" / "linked", symlink_ec);
    if (!symlink_ec) {
        const SourceFactPathResult with_link = enumerate_source_fact_paths(profile, fixture.root);
        expect(with_link.paths == result.paths, "linked directories remain outside source coverage");
    }
    std::error_code cleanup_ec;
    fs::remove_all(outside, cleanup_ec);
}

void explicit_document_aliases_preserve_selection(const fs::path& parent) {
    Fixture fixture(parent);
    fs::create_directory(fixture.root / "notes");
    std::ofstream(fixture.root / "notes/first.md") << "# Same bytes\n";
    std::ofstream(fixture.root / "notes/distinct.md") << "# Same bytes\n";
    fs::create_hard_link(fixture.root / "notes/first.md", fixture.root / "notes/alias.md");
    Profile profile;
    profile.source_extensions = {".md"};
    profile.root_files = {"notes/first.md", "notes/first.md", "notes/distinct.md"};
    profile.optional_root_files = {"notes/alias.md", "notes/missing.md"};
    expect(enumerate_source_paths(profile, fixture.root) ==
           std::vector<std::string>{"notes/distinct.md", "notes/first.md"},
           "explicit aliases deduplicate by file identity, never content or list membership");
    profile.root_files = {"notes/alias.md", "notes/distinct.md"};
    profile.optional_root_files = {"notes/first.md"};
    expect(enumerate_source_paths(profile, fixture.root) ==
           std::vector<std::string>{"notes/alias.md", "notes/distinct.md"},
           "first explicit spelling remains the selected alias");
    std::error_code symlink_error;
    fs::create_symlink(fixture.root / "notes/distinct.md", fixture.root / "notes/symlink.md", symlink_error);
    if (!symlink_error) {
        profile.root_files.push_back("notes/symlink.md");
        expect(enumerate_source_paths(profile, fixture.root).size() == 2,
               "symlink alias is not admitted");
    }
    // Each invocation observes identities anew, including replacements.
    fs::remove(fixture.root / "notes/first.md");
    std::ofstream(fixture.root / "notes/first.md") << "# Replacement\n";
    expect(enumerate_source_paths(profile, fixture.root).size() == 3,
           "replacement file identity must not reuse an earlier alias observation");
}

void root_wiki_membership(const fs::path& parent) {
    Fixture fixture(parent);
    const auto& root = fixture.root;
    Profile profile;
    profile.source_extensions = {".md"};
    std::ofstream(root / "Guide.md") << "# Guide\n";
    std::ofstream(root / "src/nested/Nested.md") << "# Nested\n";
    std::ofstream(root / ".private.md") << "# Private\n";
    std::ofstream(root / "Other.json") << "{}\n";
    std::ofstream(root / "_Sidebar.md") << "# Navigation\n";
    std::error_code ec;
    fs::create_symlink(root / "Guide.md", root / "Alias.md", ec);
    profile.include_root_wiki_pages = true;
    expect(enumerate_source_paths(profile, root).empty(), "loose Markdown does not activate wiki scope");
    if (!ec) {
        fs::create_symlink(root / "Guide.md", root / "Home.md");
        expect(enumerate_source_paths(profile, root).empty(), "a symlink cannot activate wiki scope");
        fs::remove(root / "Home.md");
    }
    std::ofstream(root / "Home.md") << "# Start\n";
    profile.include_root_wiki_pages = false;
    expect(enumerate_source_paths(profile, root).empty(), "an explicit profile must opt into wiki scope");
    profile.include_root_wiki_pages = true;
    profile.optional_root_files = {"Guide.md"};
    expect(enumerate_source_paths(profile, root) ==
               std::vector<std::string>{"Guide.md", "Home.md", "_Sidebar.md"},
           "only visible regular top-level Markdown pages are discovered once");
    profile.document_exclude_prefixes = {"Guide.md"};
    expect(enumerate_source_paths(profile, root) == std::vector<std::string>{"Home.md", "_Sidebar.md"},
           "document exclusions apply to discovered wiki pages");
    profile.document_include_prefixes = {"_Sidebar.md"};
    expect(enumerate_source_paths(profile, root) == std::vector<std::string>{"_Sidebar.md"},
           "wiki scope respects document include rules");
    profile.source_extensions = {".json"};
    expect(enumerate_source_paths(profile, root).empty(), "wiki scope respects the document extension allowlist");
}

void inventory_path_guards() {
    for (const auto* name : {"app.js", "data..old", ".github", "metrics-\xc3\xa9.md", "a/b/c"})
        expect(profile_relative_path_valid(name), "ordinary project path rejected");
    for (const auto* name : {"", ".", "..", "/root", "a/", "a\\b", "./file", "a/../b", "x/./y"})
        expect(!profile_relative_path_valid(name), "unsafe component accepted");
    expect(profile_relative_path_valid(".", true) && !profile_relative_path_valid("..", true),
           "allowing the project root also allowed its parent");
#ifndef _WIN32
    // Compare the common multi-component fast path with POSIX path
    // iteration, including repeated separators and dot-like names.
    const auto reference = [](const std::string& name) {
        if (name.empty() || name.back() == '/' || name.find('\\') != name.npos) return false;
        const fs::path path(name);
        if (path.is_absolute()) return false;
        for (const auto& part : path)
            if (part.empty() || part == "." || part == "..") return false;
        return true;
    };
    for (const auto* prefix : {"", "/", "a/", "src//dir/", ".hidden/", "../", "a/./"})
        for (const auto* leaf : {"", "x", ".env", ".x/y", "..", ".", "a.b", "...", "a\\b", "x//./y"}) {
            const auto path = std::string(prefix) + leaf;
            expect(profile_relative_path_valid(path) == reference(path), "POSIX path checks disagree");
        }
#endif
    for (const auto* path : {"docs/kb/.shin-context", "DoCs/KB/.SHIN-Context-owner",
                            "before/../docs/./kb/.shin-context-backup/state"})
        expect(shin_internal_control_path(path), "normalized internal path became visible");
    for (const auto* path : {"docs/kb/help.md", "docs/other/.shin-context", "docs/kb/.shin-context/../public"})
        expect(!shin_internal_control_path(path), "unrelated path classified as an internal control");
}

void text_classification_boundaries(const fs::path& parent) {
    Fixture fixture(parent);
    Profile profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    profile.source_fact_max_files = 512;
    profile.source_fact_max_file_bytes = 16384;
    std::map<std::string, bool> expected;
    const auto write = [&](std::string bytes, bool text) {
        const auto name = "check-" + std::to_string(expected.size());
        std::ofstream(fixture.root / name, std::ios::binary) << bytes;
        expected.emplace(name, text);
    };
    write({}, true);
    for (unsigned c = 0; c < 32; ++c) {
        const bool allowed = c == 9 || c == 10 || c == 12 || c == 13;
        for (const auto offset : {0, 31, 4095, 4096, 8192}) {
            std::string data(8193, 'a');
            data[offset] = static_cast<char>(c);
            write(std::move(data), allowed);
        }
    }
    const std::string prefix(4095, 'a');
    write(prefix + "\xf0\x9f\x8c\x8d", true);
    write(prefix + "\xf0\x9f\x8c", false);
    write(prefix + "\xc0\x80", false);
    write(prefix + '\x7f', true);
    for (const auto mode : {ProjectFiles::Scan::full, ProjectFiles::Scan::verification}) {
        std::set<std::string> visited;
        const auto selected = ProjectFiles::scan(profile, fixture.root, [&](auto batch) {
            for (const auto& item : batch) visited.insert(item.path);
        }, {}, mode);
        for (const auto& [name, text] : expected)
            expect(selected.contains(name) == text && visited.contains(name) == text,
                   "text classification changed at a control or UTF-8 boundary");
    }
}

void fingerprint_classification(const fs::path& parent) {
    Fixture fixture(parent);
    RuntimeOptions options;
    options.root = fixture.root;
    auto& profile = options.profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    profile.source_fact_max_files = 300;
    profile.source_fact_max_file_bytes = 1024 * 1024;
    const auto& root = options.root;
    std::ofstream(root / "binary", std::ios::binary).write("a\0b", 3);
    std::ofstream(root / "large.txt") << std::string(ProjectFiles::text_batch_bytes + 1, 'x');
    std::ofstream(root / "guide.md") << "# Example\n";
    for (int i = 0; i < 260; ++i) std::ofstream(root / ("input-" + std::to_string(i))) << i;
    const auto compare = [&] {
        const auto actual = observe_worktree(options);
        DoctorSourceAudit audit;
        const auto reference = observe_worktree(options, &audit);
        expect(actual.source_facts == reference.source_facts && actual.documents == reference.documents &&
               actual.source_fact_candidate_files == reference.source_fact_candidate_files &&
               actual.source_fact_capped_files == reference.source_fact_capped_files &&
               actual.exclusions.revision == reference.exclusions.revision &&
               audit.scanned_files == actual.source_facts.size(), "ordinary and audited fingerprints differ");
        return actual;
    };
    const auto cold = compare();
    expect(cold.source_facts.size() == 265 && cold.documents.contains("guide.md") &&
           !cold.source_facts.contains("binary"), "cold selection changed text eligibility");
    const auto classified = [&] {
        std::set<std::string> delivered;
        (void)ProjectFiles::scan(profile, root, [&](std::span<const ProjectFiles::VerifiedText> batch) {
            for (const auto& item : batch)
                expect(delivered.insert(item.path).second, "classification delivered a duplicate");
        }, {}, ProjectFiles::Scan::fingerprint);
        return delivered;
    };
    expect(classified().empty(), "a warm fingerprint walk requested a second read");
    std::ofstream(root / "added") << "new";
    expect(classified() == std::set<std::string>{"added"}, "new classification omitted or visited warm paths");
    const auto stamp = fs::last_write_time(root / "input-0");
    fs::remove(root / "input-0");
    std::ofstream(root / "input-0") << "a";
    fs::last_write_time(root / "input-0", stamp);
    std::ofstream(root / "binary") << "now text";
    std::ofstream(root / "input-1", std::ios::binary).put('\0');
    std::ofstream(root / ".shinignore") << "input-2\n";
    const auto mixed = compare();
    expect(mixed.source_facts.at("input-0").content_hash == fnv1a64("a") &&
           mixed.source_facts.contains("binary") && !mixed.source_facts.contains("input-1") &&
           !mixed.source_facts.contains("input-2"), "mixed classifications hid a changed source");
    profile.source_fact_max_files = 2;
    std::ofstream(root / "aaa") << "first";
    const auto capped = compare();
    expect(capped.source_fact_capped_files > 0 && capped.source_facts.size() == 2 &&
           capped.source_facts.contains("aaa"), "capping retained a provisional selection");
}

void interrupted_inventory(const fs::path& parent) {
    Fixture fixture(parent);
    RuntimeOptions options;
    options.root = fixture.root / "audit";
    fs::create_directory(options.root);
    options.profile.automatic_project_files = true;
    options.profile.source_fact_roots = {"."};
    options.profile.source_fact_max_files = 10;
    options.profile.source_fact_max_file_bytes = 1024 * 1024;
    // One file per visitor batch, independent of directory order.
    const std::vector<std::string> names{"a.cpp", "b.cpp", "c.cpp"};
    const auto fill = [&](char value) {
        for (const auto& name : names) {
            const auto path = options.root / name;
            std::ofstream(path, std::ios::binary) << std::string(ProjectFiles::text_batch_bytes, value);
            fs::last_write_time(path, fs::file_time_type::clock::now() - std::chrono::seconds(10 * (value - 'a')));
        }
    };
    fill('a');
    const auto original = observe_worktree(options);
    unsigned signals = 0;
    DoctorSourceAudit audit;
    const auto delayed = observe_worktree(options, &audit, [] { return false; }, nullptr, nullptr,
                                          [&] { ++signals; return true; });
    expect(signals == 1 && audit.scanned_files == names.size() && delayed.source_facts == original.source_facts,
           "a late notification cancelled the audit or kept requesting extra checks");

    audit = {};
    bool closed = false, stopped = false;
    try {
        (void)observe_worktree(options, &audit, [&] { closed = true; return false; }, nullptr, nullptr, [&] {
            fill('b');
            return true;
        });
    } catch (const CliError& error) { stopped = error.code() == "file-changed-during-verification"; }
    expect(stopped && !closed && audit.scanned_files == 1, "continued reading after a confirmed edit");

    // A harmless early signal must not mask a later, undelivered change.
    audit = {};
    stopped = false;
    try {
        (void)observe_worktree(options, &audit, [&] { fill('c'); return true; }, nullptr, nullptr, [] { return true; });
    } catch (const CliError& error) { stopped = error.code() == "file-changed-during-verification"; }
    expect(stopped && audit.scanned_files == names.size(), "early probe replaced the final live stamp check");
}

void automatic_membership_and_exclusion_fences(const fs::path& parent) {
    Fixture fixture(parent);
    const auto& root = fixture.root;
    Profile profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    profile.source_fact_max_file_bytes = 128;
    fs::create_directories(root / "bin");
    fs::create_directories(root / "guides");
    fs::create_directories(root / "hidden");
    fs::create_directories(root / ".github" / "workflows");
    std::ofstream(root / "bin" / "launch") << "#!/bin/sh\necho launch\n";
    std::ofstream(root / ".github/workflows/check.yml") << "name: checks\n";
    std::ofstream(root / "guides/Walkthrough.md") << "# Walkthrough\n";
    std::ofstream(root / "hidden/private.cpp") << "int restricted;";
    std::ofstream(root / "src/nested/raw.unknown", std::ios::binary).write("a\0b", 3);
    std::ofstream(root / "src/bad.js", std::ios::binary).put(static_cast<char>(0xff));
    std::ofstream(root / "big.unknown") << std::string(129, 'a');
    std::ofstream(root / ".env") << "ordinary text in a credential file";
#ifndef _WIN32
    fs::create_directory(root / "line\nbreak");
    std::ofstream(root / "line\nbreak/ignored.txt") << "excluded";
    std::ofstream(root / "line\nbreak/other.js") << "not a valid source locator";
    std::ofstream(root / (std::string("locale-") + static_cast<char>(0xff))) << "unrepresentable path";
#endif
    std::ofstream(root / ".shinignore") << "\xEF\xBB\xBF  /hidden/\r\n# exclusions\n**/*.pending\nignored.tx?\n";
    auto conflicting = profile;
    conflicting.document_exclude_prefixes = {"private"};
    bool refused = false;
    try { (void)ProjectFiles::scan(conflicting, root); }
    catch (const CliError& error) { refused = error.code() == "conflicting-project-selection"; }
    expect(refused, "an automatic scan cannot silently discard another selection policy");
    const auto selected = ProjectFiles::scan(profile, root);
    expect(selected.sources.paths == std::vector<std::string>{".github/workflows/check.yml", "bin/launch",
               "guides/Walkthrough.md", "src/nested/picked.cpp"}, "automatic membership and selective globs");
    expect(selected.documents == std::vector<std::string>{"guides/Walkthrough.md"} &&
               selected.omissions.oversized_files == 1 && selected.omissions.binary_files == 2,
           "detect actual bounded text including misleading suffixes");
    expect(selected.link_status("hidden/nonexistent.md") == "outside-scope" &&
               selected.link_status("hidden/private.cpp") == "outside-scope" &&
               selected.link_status("../outside") == "outside-scope" &&
               selected.link_status("guides/Missing.md") == "broken", "excluded paths reveal no existence");
    expect(automatic_project_event_relevant(root, ".shinignore", false) &&
               automatic_project_event_relevant(root, "bin/new-util", false) &&
               !automatic_project_event_relevant(root, "hidden/new.cpp", false),
           "watch admitted changes and changes to scope");
    expect(!skip_common_project_directory("bin") && !skip_common_project_directory(".mvn") &&
               !skip_common_project_directory("BIN") && skip_common_project_directory("build") &&
               skip_common_project_directory("node_modules"),
           "scheduler must wake for automatic script and Maven edits but ignore shared build outputs");
    std::ofstream(root / ".shinignore") << "!../hidden/private.cpp\n";
    bool invalid = false;
    try { (void)ProjectFiles::scan(profile, root); }
    catch (const CliError& error) { invalid = error.code() == "invalid-project-exclusions"; }
    expect(invalid, "malformed exclusions fail closed");
    std::error_code ec;
    fs::remove(root / ".shinignore");
    fs::create_symlink(root / ".env", root / ".shinignore", ec);
    if (!ec) {
        bool unsafe = false;
        try { (void)ProjectFiles::scan(profile, root); }
        catch (const CliError& error) { unsafe = error.code() == "unsafe-project-exclusions"; }
        expect(unsafe, "symlinked policy fails closed");
    }
}

void layered_project_ignore_rules(const fs::path& parent) {
    Fixture fixture(parent);
    const auto& root = fixture.root;
    const auto write = [&](const std::string& path, const std::string& bytes) {
        fs::create_directories((root / path).parent_path());
        std::ofstream(root / path, std::ios::binary) << bytes;
    };
    write(".gitignore", "local/\n*.tmp\n/**/*.trace\n/**/*.log\n!root.log\nmixed/*\n!mixed/kept\n"
          "range[0-9].txt\nnumber[[:digit:]].txt\nliteral\\*.txt\n\\#private\n\\!private\n"
          "block/**/secret\nleaf/\n!local/ignored-by-parent.md\n");
    write("sub/.gitignore", "!keep.tmp\nonly-here.md\n/anchored\n");
    write(".shinignore", "/private/\n!/local/allowed.md\n!/local/.env\n!/node_modules/readme.md\n"
          "!sub/only-here.md\n/sub/keep.tmp\n!/mixed/file\n/mixed/file\n");
    const std::vector<std::pair<std::string, bool>> files = {
        {"local/allowed.md", true}, {"local/other.md", false}, {"local/ignored-by-parent.md", false},
        {"local/.env", false}, {"node_modules/readme.md", false}, {"private/note", false},
        {"sub/only-here.md", true}, {"sub/keep.tmp", false}, {"sub/other.tmp", false},
        {"sub/anchored", false}, {"sub/deeper/anchored", true}, {"only-here.md", true},
        {"mixed/kept", true}, {"mixed/file", false}, {"nested/range3.txt", false}, {"rangeQ.txt", true},
        {"number4.txt", false}, {"numberA.txt", true}, {"#private", false}, {"!private", false},
        {"leaf", true}, {"elsewhere/leaf/note", false}, {"root.log", true},
        {"sub/other.log", false}, {"block/secret", false}, {"block/a/b/secret", false},
        {"block/a/b/public", true}
    };
    for (const auto& [path, allowed] : files) write(path, "bounded text\n");
    Profile profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    auto scanned = ProjectFiles::scan(profile, root);
    for (const auto& [path, allowed] : files) {
        expect(scanned.contains(path) == allowed, "layered selection for " + path);
        expect(automatic_project_event_relevant(root, path, false) == allowed, "watch selection for " + path);
        expect(scanned.link_status(path) == (allowed ? "ok" : "outside-scope"), "link scope for " + path);
    }
    expect(!automatic_project_event_relevant(root, "elsewhere/leaf", true), "prune an unrelated ignored tree");
    expect(automatic_project_event_relevant(root, "local", true), "watch parents of explicit inclusions");
    expect(!automatic_project_event_relevant(root, "local/.gitignore", false) &&
           automatic_project_event_relevant(root, "sub/.gitignore", false) &&
           automatic_project_event_relevant(root, "sub/.gitignore", true), "watch effective Git rule files and replacements");
    expect(scanned.link_status("node_modules") == "outside-scope", "kit-excluded directories stay outside link scope");
    expect(scanned.exclusions.current(root), "published exclusions match before a change");
    const auto rules = root / "sub/.gitignore";
    const auto stamp = fs::last_write_time(rules);
    write("sub/.gitignore", "!skip.tmp\nonly-here.md\n/anchored\n");
    fs::last_write_time(rules, stamp);
    expect(!scanned.exclusions.current(root), "matching size and timestamp must not hide changed rule bytes");
    write("sub/.gitignore", "!keep.tmp\nonly-here.md\n/anchored\n");
    bool inserted = false;
    expect(!scanned.exclusions.current(root, [&](const auto& path, const auto&) {
        if (path == ".gitignore") {
            write("block/a/.gitignore", "public\n");
            inserted = true;
        }
    }) && inserted, "observe a new rule created before its directory is visited");
    fs::remove(root / "block/a/.gitignore");
#ifndef _WIN32
    // The pinned directory still contains the expected rules after a rename.
    // It is no longer authoritative for the spelling supplied by the caller.
    Fixture replacement(parent);
    const auto moved = root.string() + "-moved";
    bool swapped = false;
    const auto unchanged = scanned.exclusions.current(root, [&](const auto& path, const auto&) {
        if (path == "sub/.gitignore") {
            fs::rename(root, moved);
            fs::rename(replacement.root, root);
            swapped = true;
        }
    });
    if (swapped) {
        fs::rename(root, replacement.root);
        fs::rename(moved, root);
    }
    expect(swapped && !unchanged, "replacing the root during the exclusion pass must revoke the result");
#endif
    fs::create_directory(root / "new-empty-directory");
    expect(ProjectFiles::scan(profile, root).exclusions.revision == scanned.exclusions.revision,
           "a directory without ignore rules does not change the policy revision");
    write("block/a/.gitignore", "public\n");
    expect(!scanned.exclusions.current(root), "new nested rules revoke the previous publication immediately");
    fs::remove(root / "block/a/.gitignore");
    expect(scanned.exclusions.current(root), "identical policy after deletion");
    write(".gitignore", "sub/\n");
    expect(!scanned.exclusions.current(root), "root Git rule edit invalidates the previous scope");

    std::error_code ec;
    fs::remove(root / ".gitignore");
    fs::create_symlink(root / "private/note", root / ".gitignore", ec);
    if (!ec) expect(ProjectFiles::scan(profile, root).contains("local/other.md"), "ignore Git rule symlinks");
}

void audited_selection_matches_full_discovery(const fs::path& parent) {
    Fixture fixture(parent);
    const auto& root = fixture.root;
    Profile profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    profile.source_fact_max_file_bytes = 128;
    const auto put = [&](const char* name, const std::string& bytes) {
        std::ofstream(root / name, std::ios::binary) << bytes;
    };
    put("src/nested/binary", std::string("a\0b", 3));
    put("guide.md", "# Guide\n");
    put("src/.gitignore", "*.pending\n");
    put(".shinignore", "ignored.txt\n");
    using Bodies = std::map<std::string, std::string>;
    const auto compare = [&] {
        const auto read = [&](ProjectFiles::Scan mode) {
            Bodies bodies;
            auto files = ProjectFiles::scan(profile, root, [&](auto batch) {
                for (const auto& file : batch) {
                    expect(file.metadata.byte_count == file.content.size() && file.content_hash == fnv1a64(file.content) &&
                           bodies.emplace(file.path, file.content).second,
                           "audit returned a duplicate or mismatched source");
                }
            }, {}, mode);
            expect(std::ranges::equal(files.sources.paths, std::views::keys(bodies)),
                   "visitor coverage differs from the uncapped selection");
            return std::pair{std::move(files), std::move(bodies)};
        };
        auto [fast, bytes] = read(ProjectFiles::Scan::reconciliation);
        auto [full, reference] = read(ProjectFiles::Scan::full);
        expect(bytes == reference && fast.summary() == full.summary() && fast.documents == full.documents &&
               fast.exclusions.revision == full.exclusions.revision &&
               fast.exclusions.directories == full.exclusions.directories,
               "reconciled source audit differs from full enumeration");
        return bytes;
    };
    const auto first = compare();
    expect(first.contains("guide.md") && !first.contains("src/nested/binary") &&
           !first.contains("src/ignored.txt"), "cold selection did not honor file types and exclusions");
    expect(compare() == first, "warm audit skipped unchanged source bytes");
    put("guide.md", std::string("a\0b", 3));
    put("src/nested/binary", "now readable");
    fs::rename(root / "src/nested/picked.cpp", root / "src/nested/renamed.cpp");
    put("src/nested/new.cpp", "int answer;");
    fs::remove(root / "src/.gitignore");
    put(".shinignore", "renamed.cpp\n");
    const auto changed = compare();
    expect(!changed.contains("guide.md") && changed.at("src/nested/binary") == "now readable" &&
           changed.at("src/nested/new.cpp") == "int answer;" && changed.contains("src/ignored.txt") &&
           changed.contains("src/nested/ignored.pending") && !changed.contains("src/nested/renamed.cpp") &&
           !changed.contains("src/nested/picked.cpp"), "stale name, classification or directory rule was reused");
    std::error_code error;
    fs::create_symlink(root / "src/ignored.txt", root / "src/nested/alias", error);
    if (!error) expect(compare() == changed, "fallback exposed an alias or delivered provisional bytes");
}

void classification_handoff(const fs::path& parent) {
    Fixture fixture(parent), other(parent);
    RuntimeOptions options;
    options.root = fs::canonical(fixture.root);
    auto& profile = options.profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    const auto picked = options.root / "src/nested/picked.cpp";
    const auto binary = options.root / "src/nested/payload";
    std::ofstream(binary, std::ios::binary).write("a\0b", 3);
    const auto known = observe_interactive_worktree_metadata(options);
    const auto hints = take_project_classifications(options.root);
    const auto peer = [&](const fs::path& root) {
        return std::async(std::launch::async, [&] {
            return ProjectFiles::scan(profile, root, {}, {}, ProjectFiles::Scan::verification, nullptr, {}, hints.get());
        }).get();
    };
    const auto warm = peer(options.root);
    expect(!known.payload.empty() && warm.sources.paths == known.fact_paths &&
           warm.classification_reads == 0 && warm.omissions.binary_files == 1,
           "a new reader thread reopened already classified files");
    struct Cancel {};
    bool cancelled = false;
    try {
        ProjectFiles::scan(profile, options.root, {}, [&] {
            const auto concurrent = peer(options.root);
            expect(concurrent.sources.paths == known.fact_paths && concurrent.classification_reads > 0,
                   "a concurrent scan waited for or reused a busy classification table");
            const auto nested = ProjectFiles::scan(profile, options.root, {}, {}, ProjectFiles::Scan::verification,
                                                   nullptr, {}, hints.get());
            expect(nested.sources.paths == known.fact_paths && nested.classification_reads > 0,
                   "a reentrant scan did not use its independent fallback");
            throw Cancel{};
        }, ProjectFiles::Scan::verification, nullptr, {}, hints.get());
    } catch (const Cancel&) {
        cancelled = true;
    }
    expect(cancelled && peer(options.root).classification_reads == 0,
           "a cancelled scan stranded a reader's classification table");
    const auto unrelated = peer(other.root);
    expect(unrelated.classification_reads > 0 && unrelated.omissions.binary_files == 0,
           "one reader's hints authorized a different project");
    const auto again = std::async(std::launch::async, [&] {
        return observe_interactive_worktree_metadata(options, {}, hints.get());
    }).get();
    expect(again.payload == known.payload && again.fact_paths == known.fact_paths,
           "the interactive fallback lost its independent observation");
    const auto old_time = fs::last_write_time(binary);
    const auto replacement = options.root / "other";
    std::ofstream(replacement, std::ios::binary) << "abc";
    fs::last_write_time(replacement, old_time);
    fs::remove(binary);
    fs::rename(replacement, binary);
    std::ofstream(picked, std::ios::binary).write("a\0b", 3);
    std::ofstream(options.root / "src/.gitignore") << "ignored.txt\n";
    std::ofstream(options.root / "src/new.md") << "# New\n";
    const auto changed = peer(options.root);
    expect(changed.contains("src/nested/payload") && !changed.contains("src/nested/picked.cpp") &&
           !changed.contains("src/ignored.txt") && changed.documents == std::vector<std::string>{"src/new.md"} &&
           changed.classification_reads >= 3, "a stale type, rule or directory entry survived a handoff");
    fs::remove(options.root / "src/new.md");
    std::ofstream(options.root / ".shinignore") << "/src/nested/payload\n";
    const auto now = peer(options.root);
    expect(!now.contains("src/nested/payload") && now.documents.empty(),
           "reader cache hid a removal or new project policy");
}

#ifdef __APPLE__
void medium_audit_matches_serial_discovery(const fs::path& parent) {
    Fixture fixture(parent);
    const auto root = fs::canonical(fixture.root);
    Profile profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    for (int i = 0; i < 32; ++i) {
        const auto dir = root / ("lib-" + std::to_string(i));
        fs::create_directory(dir);
        for (int j = 0; j < 16; ++j)
            std::ofstream(dir / ("file-" + std::to_string(j))) << i << "/" << j;
    }
    // The byte limit splits these siblings before the file count does.
    for (int i = 0; i < 4; ++i)
        std::ofstream(root / ("large-" + std::to_string(i))) << std::string(130 * 1024, static_cast<char>('a' + i));
    VerifiedSnapshot hints;
    const auto initial = ProjectFiles::scan(profile, root);
    for (const auto& path : initial.sources.paths)
        hints.source_facts.emplace(path, SIZE_MAX); // An audit must use only the key.
    expect(has_large_project_classification(root) && !has_large_project_classification(root / "src"),
           "medium audit did not isolate warm classifications by root");
    fs::rename(root / "lib-9/file-3", root / "lib-9/new");
    std::ofstream(root / "lib-4/file-1", std::ios::binary).write("a\0b", 3);
    std::ofstream(root / "lib-6/.gitignore") << "file-2\n";
    const auto read = [&](ProjectFiles::Scan mode, unsigned workers) {
        const ScopedWorkerLimit limit(workers);
        std::map<std::string, std::string> bodies;
        const auto files = ProjectFiles::scan(profile, root, [&](auto batch) {
            for (const auto& item : batch)
                expect(item.content_hash == fnv1a64(item.content) && bodies.emplace(item.path, item.content).second,
                       "incorrect or repeated medium audit read");
        }, {}, mode, &hints.source_facts);
        expect(std::ranges::equal(files.sources.paths, std::views::keys(bodies)), "incomplete medium audit");
        return bodies;
    };
    const auto cold = std::async(std::launch::async, [&] {
        expect(!has_large_project_classification(root), "cold audit inherited another thread's hints");
        return read(ProjectFiles::Scan::verification, 2);
    }).get();
    const auto warm = read(ProjectFiles::Scan::verification, 2);
    expect(cold == warm && cold == read(ProjectFiles::Scan::full, 1) && cold.contains("lib-9/new") &&
           !cold.contains("lib-9/file-3") && !cold.contains("lib-4/file-1") && !cold.contains("lib-6/file-2"),
           "stale names, binary data or excluded files survived medium discovery");
}

void wide_reconciliation_matches_serial_discovery(const fs::path& parent) {
    Fixture fixture(parent);
    const auto root = fs::canonical(fixture.root);
    Profile profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    // Cross the 64-name prediction boundary and exhaust the shared batch
    // between siblings. A streamed listing must not displace a saved slice.
    for (int i = 0; i < 192; ++i) {
        const auto dir = root / ("group-" + std::to_string(i));
        fs::create_directory(dir);
        const int count = i >= 70 && i < 100 ? 63 + i % 3 : (i == 190 ? 30 : 12);
        for (int j = 0; j < count; ++j)
            std::ofstream(dir / ("file-" + std::to_string(j))) << i << "/" << j;
    }
    fs::create_directory(root / "group-empty");
    const auto read = [&](ProjectFiles::Scan mode, unsigned workers, const VerifiedSnapshot* hints = nullptr) {
        const auto owner = std::this_thread::get_id();
        ScopedWorkerLimit limit(workers);
        std::map<std::string, std::string> bodies;
        auto files = ProjectFiles::scan(profile, root, [&](auto batch) {
            expect(std::this_thread::get_id() == owner, "visitor ran outside the selection thread");
            for (const auto& file : batch)
                expect(file.content_hash == fnv1a64(file.content) && bodies.emplace(file.path, file.content).second,
                       "mismatched fingerprint or duplicate provisional visit");
        }, {}, mode, hints ? &hints->source_facts : nullptr);
        expect(std::ranges::equal(files.sources.paths, std::views::keys(bodies)), "incomplete wide selection");
        return std::pair{std::move(files), std::move(bodies)};
    };
    VerifiedSnapshot published;
    const auto cold = [&](unsigned workers) {
        // A fresh thread has no remembered file classifications, just like
        // the speculative reader in a separate process.
        return std::async(std::launch::async, [&] {
            return read(ProjectFiles::Scan::verification, workers, &published);
        }).get();
    };
    const auto compare = [&] {
        auto [parallel, actual] = read(ProjectFiles::Scan::verification, 2);
        auto [serial, reference] = read(ProjectFiles::Scan::full, 1);
        expect(actual == reference && parallel.summary() == serial.summary() &&
               parallel.sources.text_bytes == serial.sources.text_bytes &&
               parallel.exclusions.directories == serial.exclusions.directories,
               "parallel directory checks differ from fresh serial discovery");
        auto [preload, audited] = cold(2);
        expect(audited == reference && preload.summary() == serial.summary() &&
               preload.documents == serial.documents && preload.sources.text_bytes == serial.sources.text_bytes &&
               preload.exclusions.directories == serial.exclusions.directories,
               "published names changed cold source coverage or exclusions");
        auto [limited, checked] = cold(1);
        expect(checked == reference && limited.summary() == serial.summary() &&
               limited.documents == serial.documents && limited.sources.text_bytes == serial.sources.text_bytes &&
               limited.exclusions.directories == serial.exclusions.directories &&
               limited.exclusions.revision == serial.exclusions.revision,
               "serial preload reused a stale name, body, or ignore policy");
        return actual;
    };
    const auto original = read(ProjectFiles::Scan::full, 1);
    expect(has_large_project_classification(root) && !has_large_project_classification(root.parent_path()) &&
           !has_large_project_classification(root / "group-93"), "another root supplied warm scheduling hints");
    for (const auto& path : original.first.sources.paths) published.source_facts.emplace(path, SIZE_MAX);
    expect(compare() == original.second, "warm sibling lookup changed the inventory");
    // A late mismatch must release just the provisional names from this
    // directory. Later siblings may reuse that space immediately.
    fs::rename(root / "group-91/file-9", root / "group-91/replaced");
    const auto replaced = compare();
    expect(replaced.contains("group-91/replaced") && !replaced.contains("group-91/file-9") &&
           replaced.at("group-92/file-64") == "92/64", "failed prediction crossed a listing boundary");
    fs::rename(root / "group-91/replaced", root / "group-91/file-9");
    // On APFS the first callbacks cover the wide root. Interrupt the
    // following groups while the owner may be closing one batch and the
    // helper is probing another. No helper may survive the interrupted scan.
    struct Cancel {};
    const auto owner = std::this_thread::get_id();
    unsigned callbacks = 0;
    try {
        ScopedWorkerLimit limit(2);
        (void)ProjectFiles::scan(profile, root, {}, {}, ProjectFiles::Scan::verification, nullptr, [&] {
            expect(std::this_thread::get_id() == owner, "probe helper invoked the progress callback");
            if (++callbacks == 6) throw Cancel{};
        });
        throw std::runtime_error("cancelled directory walk returned an inventory");
    } catch (const Cancel&) {}
    expect(read(ProjectFiles::Scan::verification, 2).second == original.second,
           "cancelled directory walk affected the following scan");
    expect(read(ProjectFiles::Scan::reconciliation, 2).second == original.second,
           "periodic reconciliation changed the inventory");
    expect(read(ProjectFiles::Scan::verification, 1).second == original.second,
           "single-worker reconciliation changed the inventory");
    // Give every queued parent a child. Include empty directories, rules
    // scoped to one sibling, and paths that only a final partial batch sees.
    for (int i = 0; i < 192; ++i) {
        const auto child = root / ("group-" + std::to_string(i)) / "nested";
        fs::create_directory(child);
        if (i % 5 == 0) continue;
        std::ofstream(child / "item.ts") << i;
        if (i % 3 == 0) std::ofstream(child / ".gitignore") << "item.ts\n";
    }
    const auto nested = compare();
    for (int i = 0; i < 192; ++i)
        expect(nested.contains("group-" + std::to_string(i) + "/nested/item.ts") ==
                   (i % 5 != 0 && i % 3 != 0), "a child inherited the wrong selection");
    fs::rename(root / "group-99/file-0", root / "group-99/renamed");
    fs::remove(root / "group-97/file-2");
    fs::create_directory(root / "group-97/file-2");
    std::ofstream(root / "group-97/file-2/child") << "new";
    std::ofstream(root / "group-98/.gitignore") << "file-4\n";
    fs::create_directory(root / "group-98/extra");
    std::ofstream(root / "group-190/file-0") << "edit!";
    std::ofstream(root / "group-96/file-0", std::ios::binary) << std::string("x\0y", 3);
    std::ofstream(root / "group-95/new.md") << "new";
    fs::rename(root / "group-94/file-0", root / "group-94/FILE-0");
    const auto stamp = fs::last_write_time(root / "group-93/file-0");
    std::ofstream(root / "group-93/file-0") << "edit";
    fs::last_write_time(root / "group-93/file-0", stamp);
    const auto changed = compare();
    expect(changed.contains("group-99/renamed") && changed.at("group-97/file-2/child") == "new" &&
           !changed.contains("group-98/file-4") && changed.at("group-190/file-0") == "edit!",
           "a prediction hid a new file, exclusion or replacement");
    expect(!changed.contains("group-96/file-0") && changed.at("group-95/new.md") == "new" &&
           changed.contains("group-94/FILE-0") && !changed.contains("group-94/file-0") &&
           changed.at("group-93/file-0") == "edit", "a published name concealed a live edit or type change");
    published.source_facts.emplace("../outside", SIZE_MAX);
    published.source_facts.emplace(std::string("group-93/\0alias", 15), SIZE_MAX);
    published.source_facts.emplace("group-93/file-0/child", SIZE_MAX);
    expect(cold(2).second == changed, "invalid or conflicting names affected the cold selection");
    const auto edit_after_selection = [&](ProjectFiles::Scan mode, const char* rule) {
        bool edited = false, refused = false;
        try {
            ProjectFiles::scan(profile, root, [&](auto batch) {
                // Full discovery can deliver other batches before entering
                // this directory. Wait for evidence that its rule was read.
                if (edited || !std::ranges::any_of(batch, [](const auto& file) {
                        return file.path.starts_with("group-98/");
                    })) return;
                std::ofstream(root / "group-98/.gitignore") << rule;
                edited = true;
            }, {}, mode);
        } catch (const CliError& error) {
            refused = error.code() == "file-changed-during-verification";
        }
        expect(edited && refused, "the closing fence must reject an exclusion edit during the audit");
    };
    edit_after_selection(ProjectFiles::Scan::full, "file-3\n");
    edit_after_selection(ProjectFiles::Scan::verification, "file-5\n");
    fs::create_symlink(root / "group-99/file-3", root / "group-99/alias");
    const auto retried = compare();
    expect(retried.contains("group-98/file-4") && !retried.contains("group-98/file-5") &&
           !retried.contains("group-99/alias"), "fallback retained provisional rules or exposed a symlink");
}
#endif

void automatic_document_links_resolve_from_the_document(const fs::path& parent) {
    Fixture fixture(parent);
    const auto write = [&](const std::string& path, const std::string& text) {
        const auto file = fixture.root / path;
        fs::create_directories(file.parent_path());
        std::ofstream(file) << text;
    };
    write("README.md", "# Project\n");
    write("docs/runbook.md", "# Project runbook\n");
    write("docs/project-only.md", "# Project only\n");
    write("assets/logo.svg", "<svg/>\n");
    write("packages/widget/README.md", "# Widget\n"
        "[Package runbook](docs/runbook.md)\n"
        "[Explicit logo](/assets/logo.svg)\n"
        "[Missing local file](docs/project-only.md)\n"
        "[Ignored file](docs/private.md)\n"
        "[Outside project](../../../external.md)\n");
    write("packages/widget/docs/runbook.md", "# Widget runbook\n");
    write("packages/widget/docs/private.md", "# Ignored\n");
    write(".shinignore", "packages/widget/docs/private.md\n");
    write("docs/catalog/index.json", "{\"entry\": \"README.md\"}\n");
    write("docs/catalog/README.md", "# Catalog\n");
    write("docs/changelog/index.json", "{\"entry\": \"README.md\"}\n");
    write("docs/catalog/contracts.json", "{\n"
        "  \"primary\": \"packages/widget/docs/machine/bridge.json\",\n"
        "  \"relative\": \"./docs/machine/local.json\"\n"
        "}\n");
    write("packages/widget/docs/machine/bridge.json", "{\"status\": \"active\"}\n");
    write("docs/catalog/docs/machine/local.json", "{\"status\": \"active\"}\n");

    Profile profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    const auto generated = generate_outputs(profile, fixture.root);
    expect(generated.broken_local_link_count == 1, "only the unavailable relative link is broken");
    const auto& data = generated.files.at((kGeneratedDir / "links.jsonl").generic_string());
    std::istringstream lines(data);
    std::vector<LinkRow> links;
    for (std::string line; std::getline(lines, line);) links.push_back(parse_link_row(line));
    const auto has_link = [&](std::string_view source, std::string_view destination, std::string_view status) {
        return std::any_of(links.begin(), links.end(), [&](const LinkRow& link) {
            return link.path == source && link.resolved_path == destination && link.status == status;
        });
    };
    expect(has_link("packages/widget/README.md", "packages/widget/docs/runbook.md", "ok"),
           "nested Markdown links keep their own directory even when the root has a matching file");
    expect(has_link("packages/widget/README.md", "assets/logo.svg", "ok"), "explicit project-relative link");
    expect(has_link("packages/widget/README.md", "packages/widget/docs/project-only.md", "broken"),
           "a root file cannot satisfy a missing Markdown-relative target");
    expect(has_link("packages/widget/README.md", "packages/widget/docs/private.md", "outside-scope") &&
           has_link("packages/widget/README.md", "../external.md", "outside-scope"),
           "managed exclusions and root boundaries still apply to links");
    expect(has_link("docs/catalog/index.json", "docs/catalog/README.md", "ok") &&
           has_link("docs/changelog/index.json", "README.md", "ok"),
           "bare README references in JSON catalogs prefer siblings and can refer to the project README");
    expect(has_link("docs/catalog/contracts.json", "packages/widget/docs/machine/bridge.json", "ok") &&
           has_link("docs/catalog/contracts.json", "docs/catalog/docs/machine/local.json", "ok"),
           "JSON contract references preserve the package prefix and explicit relative paths");
}

void explicit_document_inventory_at_scale(const fs::path& parent) {
    Fixture fixture(parent);
    fs::create_directory(fixture.root / "notes");
    Profile profile;
    std::vector<std::string> expected;
    for (unsigned i = 0; i < 2048; ++i) {
        const auto path = "notes/entry-" + std::to_string(i) + ".md";
        std::ofstream(fixture.root / path) << "# Inventory\n";
        profile.root_files.push_back(path);
        expected.push_back(path);
    }
    std::sort(expected.begin(), expected.end());
    expect(enumerate_source_paths(profile, fixture.root) == expected,
           "large explicit inventory retains every selected file exactly once");
}

void errors_are_typed_and_safe() {
    for (const auto& [error, expected_code, expected_category] : {
             std::tuple{std::make_error_code(std::errc::no_such_file_or_directory),
                        "file-changed-during-verification", "entry-disappeared"},
             std::tuple{std::make_error_code(std::errc::permission_denied),
                        "access-denied", "access-denied"},
             std::tuple{std::make_error_code(std::errc::io_error),
                        "source-io-error", "io-error"}}) {
        try {
            throw_source_observation_error("read-source-metadata", error);
        } catch (const CliError& caught) {
            expect(caught.code() == expected_code, "classified error code");
            expect(caught.diagnostic().at("schema_version") == "shin.source-observation-diagnostic.v1",
                   "diagnostic schema");
            expect(caught.diagnostic().at("stage") == "source-inventory", "diagnostic stage");
            expect(caught.diagnostic().at("operation") == "read-source-metadata",
                   "diagnostic operation");
            expect(caught.diagnostic().at("category") == expected_category,
                   "diagnostic category");
            expect(caught.what() == std::string("A source entry disappeared during freshness verification.") ||
                   caught.what() == std::string("Access to a source entry was denied.") ||
                   caught.what() == std::string("Source filesystem observation failed."),
                   "diagnostic exposes no source path or OS error text");
            continue;
        }
        throw std::runtime_error("source-observation: expected typed filesystem error");
    }
}

void disappeared_selected_source_is_changed(const fs::path& parent) {
    Fixture fixture(parent);
    const fs::path selected = fixture.root / "src" / "selected.cpp";
    try {
        (void)source_fingerprint_file(selected, "read-source-content");
    } catch (const CliError& error) {
        expect(error.code() == "file-changed-during-verification",
               "disappeared selected file is reported as changed");
        expect(error.diagnostic().at("category") == "entry-disappeared",
               "missing source diagnostic category");
        expect(std::string(error.what()).find(selected.string()) == std::string::npos,
               "safe source message omits path");
        return;
    }
    throw std::runtime_error("source-observation: expected selected source refusal");
}

void exhausted_resource_is_identified() {
    for (const auto& [condition, resource] : {
        std::pair{std::errc::too_many_files_open, "process-file-descriptors"},
        std::pair{std::errc::too_many_files_open_in_system, "system-file-descriptors"},
        std::pair{std::errc::not_enough_memory, "memory"}}) {
        const auto native = std::make_error_code(condition);
        try { throw_source_observation_error("read-source-content", native); }
        catch (const CliError& error) {
            expect(error.code() == "resource-exhausted", "resource error remains typed");
            expect(error.diagnostic().at("resource") == resource, "identify the exhausted resource");
            expect(error.diagnostic().at("native_error") == native.value(), "preserve numeric OS error");
#ifndef _WIN32
            if (condition == std::errc::too_many_files_open)
                expect(error.diagnostic().contains("descriptor_soft_limit"), "report actual process limit");
#endif
            continue;
        }
        throw std::runtime_error("resource refusal was not thrown");
    }
}

void actual_descriptor_exhaustion_is_safe(const fs::path& parent) {
#ifndef _WIN32
    Fixture fixture(parent);
    const auto source = fixture.root / "README.md";
    std::ofstream(source) << "# Quota\n";
    struct Pressure {
        rlimit saved{};
        std::vector<int> held;
        Pressure() {
            expect(::getrlimit(RLIMIT_NOFILE, &saved) == 0, "read fixture descriptor limit");
            auto limit = saved; limit.rlim_cur = std::min<rlim_t>(saved.rlim_cur, 128);
            expect(::setrlimit(RLIMIT_NOFILE, &limit) == 0, "set fixture descriptor limit");
            for (;;) {
                const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
                if (fd < 0) break;
                held.push_back(fd);
            }
        }
        ~Pressure() {
            for (const auto fd : held) ::close(fd);
            (void)::setrlimit(RLIMIT_NOFILE, &saved);
        }
    };
    {
        Pressure pressure;
        bool refused = false;
        try { (void)source_fingerprint_file(source, "read-source-content"); }
        catch (const CliError& error) {
            refused = true;
            expect(error.code() == "resource-exhausted", "actual exhausted descriptor refusal");
            expect(error.diagnostic().at("resource") == "process-file-descriptors", "actual EMFILE resource");
            expect(error.diagnostic().at("native_error") == EMFILE, "actual numeric EMFILE");
            expect(error.diagnostic().at("descriptor_soft_limit") <= 128, "actual process limit");
            expect(std::string(error.what()).find(source.string()) == std::string::npos, "no private path in resource refusal");
        }
        expect(refused, "exhausted source read was unexpectedly admitted");
    }
    expect(source_fingerprint_file(source, "read-source-content").metadata.byte_count > 0,
           "source read recovers when descriptors are freed");
#else
    (void)parent;
#endif
}

void manifest_order_and_edit_coverage(const fs::path& parent) {
    Fixture fixture(parent);
    RuntimeOptions options;
    options.root = fixture.root;
    auto& profile = options.profile;
    profile.id = "comparison-fixture";
    profile.config_hash = "fnv1a64:0123456789abcdef";
    WorktreeInventory inventory;
    const auto row = [](const char* path) {
        return Json{{"path", path}, {"status", "scanned"}, {"bytes", 3}, {"content_hash", "old"}};
    };
    Json manifest{{"profile", profile.id}, {"generator_version", kGeneratorVersion},
                  {"profile_config_hash", profile.config_hash}, {"profile_config", manifest_profile_config_identity(profile)},
                  {"source_count", 0}, {"sources", Json::array()},
                  {"source_fact_limits", {{"max_files", profile.source_fact_max_files},
                                          {"max_file_bytes", profile.source_fact_max_file_bytes}}},
                  {"source_fact_counts", {{"candidate_files", 4}, {"capped_files", 0}}}};
    inventory.source_fact_candidate_files = 4;
    for (const auto* path : {"a", "c", "d", "e"})
        inventory.source_facts.emplace(path, WorktreeSourceState{path, "scanned", "old", 3, {}, false});
    inventory.source_facts.at("a").content_hash = "new";
    inventory.source_facts.at("d").status = "skipped-large";
    auto& rows = manifest["source_fact_sources"];
    rows = Json::array({row("a"), row("b"), row("d"), row("e")});
    const auto ordered = compare_worktree(options, manifest, inventory, 4);
    rows = Json::array({row("e"), row("b"), row("d"), row("a")});
    expect(ordered == compare_worktree(options, manifest, inventory, 4), "manifest order changed the comparison");
    const auto& changes = ordered.at("details");
    expect(changes.size() == 4 && changes.at(0).at("path") == "a" &&
           changes.at(0).at("baseline").at("content_hash") == "old" &&
           changes.at(0).at("worktree").at("content_hash") == "new" &&
           changes.at(1).at("change") == "removed" && changes.at(2).at("change") == "added" &&
           changes.at(3).at("baseline").at("status") == "scanned", "ordered change details lost a field");
    const auto limited = compare_worktree(options, manifest, inventory, 1);
    expect(limited.at("summary") == ordered.at("summary") && limited.at("details_omitted") == 3 &&
           limited.at("details").at(0) == changes.at(0), "detail budget suppressed another change");
    for (const auto& bad : {row("e"), row("../outside"), Json{{"path", "f"}, {"bytes", -1}}}) {
        rows.push_back(bad);
        bool refused = false;
        try { (void)compare_worktree(options, manifest, inventory, 0); }
        catch (const CliError& error) { refused = error.code() == "worktree-manifest-invalid"; }
        expect(refused, "zero detail limit accepted an invalid trailing row");
        rows.erase(rows.end() - 1);
    }
}

void changed_default_budgets_invalidate_unchanged_profile(const fs::path& parent) {
    Fixture fixture(parent);
    RuntimeOptions options;
    options.root = fixture.root;
    options.profile.id = "budget-fixture";
    options.profile.config_hash = "fnv1a64:0123456789abcdef";
    WorktreeInventory inventory;
    Json manifest{{"profile", options.profile.id}, {"source_count", 0},
                  {"sources", Json::array()}, {"source_fact_sources", Json::array()},
                  {"source_fact_counts", {{"candidate_files", 0}, {"capped_files", 0}}},
                  {"generator_version", kGeneratorVersion},
                  {"profile_config_hash", profile_config_hash(options.profile)},
                  {"profile_config", manifest_profile_config_identity(options.profile)},
                  {"source_fact_limits", {{"max_files", 2000}, {"max_file_bytes", 524288}}}};
    const auto changed = compare_worktree(options, manifest, inventory, 10);
    expect(changed.at("current") == false && changed.at("summary").at("metadata_changed") == 1,
           "changed Core defaults require publication even with identical profile bytes and source inventory");
    expect(changed.at("details").at(0).at("key") == "source_fact_limits", "effective budget drift is identified");
    manifest["source_fact_limits"] = {{"max_files", options.profile.source_fact_max_files},
                                     {"max_file_bytes", options.profile.source_fact_max_file_bytes}};
    expect(compare_worktree(options, manifest, inventory, 10).at("current") == true,
           "matching effective budgets keep an otherwise identical generation current");
}

}  // namespace
}  // namespace shin::context

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::runtime_error("expected fixture parent");
        shin::context::enumeration_is_lexical_and_keeps_coverage(argv[1]);
        shin::context::explicit_document_aliases_preserve_selection(argv[1]);
        shin::context::root_wiki_membership(argv[1]);
        shin::context::inventory_path_guards();
        shin::context::text_classification_boundaries(argv[1]);
        shin::context::fingerprint_classification(argv[1]);
        shin::context::interrupted_inventory(argv[1]);
        shin::context::manifest_order_and_edit_coverage(argv[1]);
        shin::context::automatic_membership_and_exclusion_fences(argv[1]);
        shin::context::layered_project_ignore_rules(argv[1]);
        shin::context::audited_selection_matches_full_discovery(argv[1]);
        shin::context::classification_handoff(argv[1]);
#ifdef __APPLE__
        shin::context::medium_audit_matches_serial_discovery(argv[1]);
        shin::context::wide_reconciliation_matches_serial_discovery(argv[1]);
#endif
        shin::context::automatic_document_links_resolve_from_the_document(argv[1]);
        shin::context::explicit_document_inventory_at_scale(argv[1]);
        shin::context::errors_are_typed_and_safe();
        shin::context::exhausted_resource_is_identified();
        shin::context::actual_descriptor_exhaustion_is_safe(argv[1]);
        shin::context::disappeared_selected_source_is_changed(argv[1]);
        shin::context::changed_default_budgets_invalidate_unchanged_profile(argv[1]);
        std::cout << "source-observation: lexical inventory and typed errors passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
