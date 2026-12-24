#include "context_internal.h"
#include "worktree_state.h"
#include "project_files.h"

#include <chrono>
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
    for (const auto* path : {"docs/kb/.shin-context", "DoCs/KB/.SHIN-Context-owner",
                            "before/../docs/./kb/.shin-context-backup/state"})
        expect(shin_internal_control_path(path), "normalized internal path became visible");
    for (const auto* path : {"docs/kb/help.md", "docs/other/.shin-context", "docs/kb/.shin-context/../public"})
        expect(!shin_internal_control_path(path), "unrelated path classified as an internal control");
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
        shin::context::automatic_membership_and_exclusion_fences(argv[1]);
        shin::context::layered_project_ignore_rules(argv[1]);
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
