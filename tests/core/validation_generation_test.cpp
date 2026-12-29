#include "context_internal.h"
#include "validation_generation.h"
#include "generation_admission.h"
#include "worktree_state.h"
#include "generated_io.h"
#include "snapshot_verification.h"
#include <chrono>
#include <random>

namespace {
using namespace shin::context;
void expect(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
void write(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path()); std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << text; if (!out) throw std::runtime_error("fixture write failed");
}
template<class Action> std::pair<int, Json> capture(Action action) {
    std::ostringstream out; auto* previous = std::cout.rdbuf(out.rdbuf());
    int code;
    try { code = action(); } catch (...) { std::cout.rdbuf(previous); throw; }
    std::cout.rdbuf(previous);
    return {code, parse_json_text(out.str(), "command result")};
}
bool same_output(const ValidationOutput& actual, const GeneratedOutput& expected) {
    return std::ranges::equal(actual.files, expected.files, [](const auto& a, const auto& b) {
        return a.first == b.first && a.second.plain() == b.second;
    });
}
void comparison_order(const fs::path& base) {
    RuntimeOptions options;
    options.out_root = base / "comparison";
    options.profile.automatic_project_files = true;
    options.validation_generation = std::make_shared<ValidationGeneration>(options);
    GeneratedOutput expected;
    const auto manifest = (kGeneratedDir / "manifest.json").generic_string();
    const std::string changed = "changed" + std::string(131072, 'x');
    expected.files.emplace(manifest, std::string(changed.size(), 'x'));
    expected.files.emplace("a", "abc");
    expected.files.emplace("b", "missing");
    expected.files.emplace("m", "ok");
    expected.files.emplace("z", std::string(kConcurrentSnapshotBytes, 'x'));
    write(options.out_root / "a", "abd");
    write(options.out_root / "m", "ok");
    write(options.out_root / "z", expected.files.at("z"));
    write(options.out_root / manifest, changed);
    const ValidationOutput comparison(std::move(expected), true);
    for (unsigned workers : {1u, 2u, 4u}) {
        const ScopedWorkerLimit limit(workers);
        std::string id;
        const auto drift = compare_generated_files(options, comparison, &id);
        expect(drift.missing_files == std::vector<std::string>{"b"} &&
               drift.stale_files == std::vector<std::string>{"a", manifest} && id == fnv1a64(changed),
               "parallel comparison changed the manifest digest or diagnostic order");
        const auto check = compare_generated_files(options, comparison);
        expect(check.stale_files == drift.stale_files && check.missing_files == drift.missing_files,
               "check and exact freshness disagree");
    }
    fs::remove(options.out_root / manifest);
    std::string previous = "stale";
    const auto missing = compare_generated_files(options, comparison, &previous);
    expect(previous.empty() && missing.missing_files == std::vector<std::string>{"b", manifest},
           "a missing manifest inherited an earlier identity");
}
void comparison_blocks(const fs::path& base) {
    RuntimeOptions options;
    options.out_root = base / "blocks";
    options.profile.automatic_project_files = true;
    options.validation_generation = std::make_shared<ValidationGeneration>(options);
    constexpr auto block = ExpectedFile::block_size;
    std::string text(16 * block + 7, 'a');
    for (std::size_t pos = 0; pos < text.size(); pos += block)
        text[pos] = static_cast<char>(pos / block);
    auto random = text;
    std::mt19937 engine(17);
    for (auto& c : random) c = static_cast<char>(engine() & 255);
    GeneratedOutput output;
    output.files = {{"aligned", text.substr(0, 16 * block)}, {"partial", text}, {"random", random}, {"empty", ""}};
    for (const auto& [path, body] : output.files) write(options.out_root / path, body);
    const ValidationOutput expected(std::move(output), true);
    const auto& partial = expected.files.at("partial");
    expect(partial.size() == text.size() && expected.files.at("random").plain() == random,
           "packing changed the logical size or retained an unprofitable representation");
#ifdef SHIN_APPLE_COMPRESSION
    expect(partial.retained() < text.size() / 2, "compressible validation data stayed resident in full");
#else
    expect(partial.plain() == text, "portable comparisons changed their source bytes");
#endif
    const auto compare = [&] { return compare_generated_files(options, expected); };
    expect(compare().current(false), "identical full and partial comparison blocks differ");
    auto changed = text;
    for (const std::size_t pos : {std::size_t{0}, block - 1, block, text.size() - 1}) {
        changed[pos] ^= 1;
        write(options.out_root / "partial", changed);
        expect(compare().stale_files == std::vector<std::string>{"partial"}, "single-byte drift went undetected");
        changed[pos] ^= 1;
    }
    for (const auto& wrong : {text.substr(0, text.size() - 1), text + "x"}) {
        write(options.out_root / "partial", wrong);
        expect(compare().stale_files == std::vector<std::string>{"partial"}, "trailing length drift went undetected");
    }
    write(options.out_root / "partial", text);
    expect(compare().current(false), "comparison retained the previous drift result");
}

void progressive_comparison() {
    constexpr auto mib = 1024U * 1024U;
    const std::string before(mib, 'a'), later(kConcurrentSnapshotBytes + 1, 'z');
    const auto links = (kGeneratedDir / "links.jsonl").generic_string();
    const auto manifest = (kGeneratedDir / "manifest.json").generic_string();
    ValidationOutput expected;
    expect(expected.append("first", before, true) == fnv1a64(before), "wrong digest below the packing threshold");
    expected.append(links, std::string(31 * mib - 1, 'b'), true);
    const auto& first = expected.files.at("first");
    expect(first.plain() == before && expected.generated_bytes == 32 * mib - 1,
           "a small comparison was packed before the logical threshold");
    expected.append("edge", "x", true);
    expect(expected.generated_bytes == 32 * mib && expected.files.at(links).plain().size() == 31 * mib - 1,
           "packing changed logical bytes or hid link dependencies");
    expect(expected.append("last", later, true) == fnv1a64(later), "packed digest differs from the plain bytes");
    expected.append(manifest, before, true);
    const auto& last = expected.files.at("last");
    expect(first.matches(0, std::string_view(before).substr(0, ExpectedFile::block_size)) &&
           last.matches(0, std::string_view(later).substr(0, ExpectedFile::block_size)) &&
           expected.files.at(manifest).plain() == before &&
           expected.generated_bytes == 33 * mib + static_cast<long long>(later.size()),
           "progressive comparison lost plain integrity or the manifest");
#ifdef SHIN_APPLE_COMPRESSION
    expect(first.retained() < mib && last.retained() < mib,
           "files before and after the threshold must both be compacted");
#else
    expect(first.plain() == before && last.plain() == later, "portable comparison lost a complete file");
#endif
    expect(last.matches(later.size() - 1, "z") && !last.matches(later.size() - 1, "x"),
           "the final one-byte validation block was not compared");
    for (const auto workers : {1u, 2u}) {
        const ScopedWorkerLimit limit(workers);
        unsigned calls = 0;
        const auto owner = std::this_thread::get_id();
        const auto hash = hash_snapshot_artifact(later, [&] {
            ++calls;
            expect(std::this_thread::get_id() == owner, "staging callback left its owner");
        });
        expect(calls == 1 && hash == fnv1a64(later), "staging repeated the write or changed the digest");
        bool failed = false;
        try {
            (void)hash_snapshot_artifact(later, [] { throw std::length_error("private stage refused"); });
        } catch (const std::length_error&) { failed = true; }
        expect(failed, "a successful hash hid the failed write");
    }
}

void staged_profile_check(RuntimeOptions staged, std::size_t count) {
    staged.validation_checkpoint = [] {};
    unsigned checks = 0;
    const auto check = [&] { return capture([&] { return run_profile_check(staged, {"--strict"}); }); };
    staged.validation_generation = ValidationGeneration::for_refresh(staged, [&] { ++checks; return true; });
    const auto ordinary = check();
    expect(!checks && !ordinary.first, "profile consulted a watch before the opening audit");
    auto& validation = *staged.validation_generation;
    validation.start_refresh(staged, observe_worktree(staged));
    (void)validate_profile(staged, false);
    expect(!checks, "non-strict profile consulted the staged audit");
    expect(check() == ordinary && checks == 2 && validation.metrics().at("metadata_only_files") == count,
           "strict profile repeated discovery instead of checking the live opening audit");
    expect(!validation.refresh_audit(staged) && validation.metrics().at("full_passes") == 0,
           "profile check prematurely admitted the expected generation");
    expect(validation.acquire(staged) && validation.finish_refresh(staged) &&
           validation.metrics().at("verified_source_files") == count,
           "profile evidence replaced final verification");
    const auto previous = checks;
    expect(check() == ordinary && checks == previous, "completed validation supplied a later profile check");

    // If either drain fails, the fallback must see the current selection,
    // including changes between the metadata check and the second drain.
    for (unsigned lost : {1u, 2u}) {
        checks = 0;
        staged.validation_generation = ValidationGeneration::for_refresh(staged, [&] {
            if (++checks != lost) return true;
            write(staged.root / ".shinignore", "*\n");
            return false;
        });
        staged.validation_generation->start_refresh(staged, observe_worktree(staged));
        const auto fallback = check();
        expect(checks == lost && staged.validation_generation->metrics().at("metadata_only_files") == 0,
               "an uncertain watch supplied profile evidence");
        staged.validation_generation.reset();
        expect(fallback.first && fallback == check() && fallback.second.dump().find("no-indexable-source-files") !=
               std::string::npos, "lost watch bypassed ordinary source selection");
        fs::remove(staged.root / ".shinignore");
    }
    staged.validation_generation = ValidationGeneration::for_refresh(staged, [] { return true; });
    staged.validation_generation->start_refresh(staged, observe_worktree(staged));
    write(staged.root / "src/.gitignore", "absent.js\n");
    bool stopped = false;
    try { (void)check(); }
    catch (const CliError& error) { stopped = error.code() == "file-changed-during-verification"; }
    fs::remove(staged.root / "src/.gitignore");
    expect(stopped, "a quiet watch hid a changed rule with unchanged selection");
}

void test(const fs::path& base, const fs::path& registry) {
    comparison_order(base);
    comparison_blocks(base);
    progressive_comparison();
    RuntimeOptions options;
    options.root = base / "root"; options.out_root = base / "index"; options.profile_dir = base / "profiles";
    auto profile = parse_json_text(read_file(registry / "generic-source.json"), "profile");
    profile["sourceExtensions"] = {".md"}; profile["sourceFactRoots"] = {"."};
    profile["sourceFactExtensions"] = {".js", ".rsx"};
    write(options.profile_dir / "generic-source.json", profile.dump());
    options.profile = make_profile("generic-source", options.profile_dir);
    write(options.root / "README.md", "# Validation\n\n[dependency](target.bin)\n");
    write(options.root / "target.bin", "present");
    write(options.root / "src/value.js", "export function value() { return 7; }\n");
    write(options.root / "apps/CRM/screen/main.rsx", "<App><Text id=\"label\" /></App>\n");
    const auto expected = generate_outputs(options.profile, options.root);
    shin::generated_io::publish_snapshot(options.out_root, kGeneratedDir, expected.files);
    const auto lock = lock_index_for_read(options.out_root);
    auto cache = std::make_shared<ValidationGeneration>(options);
    auto before = generation_execution_count();
    auto first = cache->acquire(options);
    expect(first && same_output(*first, expected), "fresh expectation differs");
    expect(cache->acquire(options) == first, "unchanged inputs not shared");
    expect(generation_execution_count() == before + 1 && cache->metrics().at("reuses") == 1,
           "shared preparation regenerated");
    const auto count = observe_worktree(options).source_facts.size();
    expect(cache->metrics().at("full_passes") == 2 && cache->metrics().at("verified_source_files") == 2 * count,
           "ordinary gates silently used the refresh shortcut");
    // An event stream can only defer repeated byte checks until the
    // closing gate. Even an undelivered addition must prevent publication.
    bool quiet = true;
    auto refresh = [&] { return ValidationGeneration::for_refresh(options, [&] { return quiet; }); };
    // A delayed first notification cannot establish the baseline, even if
    // the next event probe would claim the selection is unchanged.
    const auto prior = observe_worktree(options);
    write(options.root / "opening.js", "export const arrived = true;\n");
    unsigned probes = 0;
    auto delayed = ValidationGeneration::for_refresh(options, [&] { ++probes; return true; });
    bool mismatch = false;
    try { (void)delayed->start_refresh(options, prior); }
    catch (const CliError& error) { mismatch = error.code() == "file-changed-during-verification"; }
    fs::remove(options.root / "opening.js");
    expect(mismatch && probes == 0, "opening audit accepted a stale inventory or used an event hint");
    // Staged validation may use the observed paths to schedule reads, but
    // neither accurate stamps nor a quiet stream may stand in for the bytes.
    const auto rejects_opening = [&](const WorktreeInventory& input) {
        auto attempt = ValidationGeneration::for_refresh(options, [&] { ++probes; return true; });
        try { (void)attempt->start_refresh(options, input); }
        catch (const CliError&) { return probes == 0; }
        return false;
    };
    auto wrong = prior;
    wrong.source_facts.at("src/value.js").content_hash = fnv1a64("other");
    expect(rejects_opening(wrong), "opening accepted a different hash with identical live stamps");
    wrong = prior;
    wrong.documents.at("README.md").content_hash = fnv1a64("other");
    expect(rejects_opening(wrong), "opening accepted different document and source hashes");
    wrong = prior;
    wrong.source_facts.at("src/value.js").path = "src/alias.js";
    expect(rejects_opening(wrong), "opening accepted a different recorded path");
    fs::create_directory(options.root / "new-scope");
    expect(rejects_opening(prior), "opening accepted a new empty ignore scope");
    fs::remove(options.root / "new-scope");
    write(options.root / "src/.gitignore", "absent.js\n");
    expect(rejects_opening(prior), "opening accepted different rules with unchanged selection");
    fs::remove(options.root / "src/.gitignore");
    staged_profile_check(options, count);
    auto shared = refresh();
    const auto started = generation_execution_count();
    const auto baseline = observe_worktree(options);
    const auto input_start = SteadyClock::now();
    const auto opening = shared->start_refresh(options, baseline);
    const auto input_ms = elapsed_ms_since(input_start);
    const auto times = shared->metrics().at("candidate_inputs");
    double accounted_ms = 0;
    for (const auto* key : {"input_select_ms", "input_extract_ms", "input_assemble_ms", "input_fence_ms",
                            "input_render_ms", "input_admit_ms"}) {
        const auto ms = times.at(key).get<double>();
        expect(ms >= 0, "negative opening interval");
        accounted_ms += ms;
    }
    expect(times.size() == 6 && accounted_ms <= input_ms + 0.01, "opening intervals overlap");
    expect(opening == generation_fingerprint(options) && generation_execution_count() == started + 1,
           "opening must derive a fresh independent expectation with the same fingerprint");
    const auto generation = shared->acquire(options);
    expect(generation && same_output(*generation, expected) && shared->acquire(options) == generation &&
           generation_execution_count() == started + 1 && shared->refresh_audit(options) &&
           shared->metrics().at("metadata_only_files") == 3 * count &&
           shared->metrics().at("verified_source_files") == 0, "intermediate gates repeated full reads");
    expect(!shared->metrics().contains("closing_ms"), "premature closing measurements");
    const auto closing = SteadyClock::now();
    const auto evidence = shared->finish_refresh(options);
    const auto closing_ms = elapsed_ms_since(closing);
    const auto intervals = shared->metrics().at("closing_ms");
    double elapsed = 0;
    for (const auto* part : {"release", "before", "bytes", "after"}) {
        const auto value = intervals.at(part).get<double>();
        expect(value >= 0, "invalid closing interval");
        elapsed += value;
    }
    expect(intervals.size() == 4 && elapsed <= closing_ms + .01, "overlapping closing measurements");
    expect(evidence && evidence->inventory.source_facts == observe_worktree(options).source_facts &&
           evidence->audit.scanned_files == count, "closing pass lost the audited inventory");
    expect(shared->metrics().at("full_passes") == 1 && shared->metrics().at("verified_source_files") == count &&
           !shared->acquire(options),
           "refresh did not finish with one independent byte check");
    expect(shared->metrics().at("retained_bytes") == 0 && same_output(*generation, expected),
           "closing retained the cache or invalidated a caller's expectation");
    // The earlier expectation is provisional. Reject a change before the
    // first gate even with a quiet event stream. The closing check is also
    // mandatory for an addition which is invisible to per-file stamps.
    shared = refresh();
    shared->start_refresh(options, observe_worktree(options));
    write(options.root / "src/value.js", "export function value() { return 9; }\n");
    expect(!shared->acquire(options) && !shared->finish_refresh(options),
           "the first gate used an expectation after an intervening edit");
    write(options.root / "src/value.js", "export function value() { return 7; }\n");
    // Model a delayed event. A publisher with a staged expectation must
    // propagate the live stamp mismatch even if every watch says quiet.
    for (bool first_gate : {true, false}) {
        auto publisher = options;
        publisher.validation_checkpoint = [] {};
        publisher.validation_generation = refresh();
        auto& staged_validation = *publisher.validation_generation;
        staged_validation.start_refresh(publisher, observe_worktree(publisher));
        if (!first_gate) expect(same_output(*validation_generated_output(publisher), expected),
                                "initial publisher gate failed");
        const auto path = options.root / "src/value.js";
        const auto stamp = fs::last_write_time(path);
        const auto runs = generation_execution_count();
        const auto replacement = base / "replacement.js";
        write(replacement, "export function value() { return 9; }\n");
        fs::remove(path);
        fs::rename(replacement, path);
        fs::last_write_time(path, stamp);
        bool stopped = false;
        try { (void)validation_generated_output(publisher); }
        catch (const CliError& error) { stopped = error.code() == "file-changed-during-verification"; }
        const auto metrics = staged_validation.metrics();
        expect(stopped && generation_execution_count() == runs && metrics.at("invalidations") == 1 &&
               metrics.at("retained_bytes") == 0 && !staged_validation.refresh_audit(publisher),
               "publisher regenerated or retained a superseded expectation");
        write(path, "export function value() { return 7; }\n");
    }
    shared = refresh();
    shared->start_refresh(options, observe_worktree(options));
    const std::weak_ptr<const ValidationOutput> staged = shared->acquire(options);
    expect(!staged.expired(), "missing staged expectation");
    write(options.root / "later.js", "export const arrived = true;\n");
    mismatch = false;
    try { (void)shared->finish_refresh(options); }
    catch (const CliError& error) { mismatch = error.code() == "file-changed-during-verification"; }
    fs::remove(options.root / "later.js");
    expect(mismatch && !shared->metrics().contains("closing_ms"),
           "an omitted notification bypassed the staged closing check");
    expect(staged.expired() && !shared->acquire(options), "a rejected close kept the expectation alive");
    const auto observed = [&] {
        auto input = std::make_unique<AuditedWorktree>();
        input->inventory = observe_worktree(options, &input->audit);
        return PublicationObservation{load_verified_snapshot(options.out_root), std::move(input)};
    };
    shared = refresh();
    expect(shared->start_qualification(options, observed()) == opening &&
           !shared->metrics().contains("candidate_inputs"), "cold opening repeated the staged audit");
    expect(shared->acquire(options) && shared->refresh_audit(options), "cold observation lost the source audit");
    const auto closed = shared->finish_refresh(options);
    expect(closed && closed->audit.scanned_files == count && shared->metrics().at("verified_source_files") == count,
           "cold qualification did not close with a complete byte check");
    shared = refresh();
    expect(bool(shared->acquire(options)), "missing refresh baseline");
    quiet = false;
    expect(shared->acquire(options) && shared->metrics().at("verified_source_files") == count,
           "lost observation did not restore full verification");
    shared->finish_refresh(options);
    expect(shared->metrics().at("full_passes") == 2 &&
           shared->metrics().at("verified_source_files") == 2 * count,
           "an intermediate fallback replaced the mandatory closing check");
    quiet = true;
    shared = refresh();
    expect(shared->start_qualification(options, observed()) == opening, "cold reopen changed the fingerprint");
    expect(bool(shared->acquire(options)), "missing quiet baseline");
    write(options.root / "undelivered.js", "export const missing = 1;");
    bool rejected = false;
    try { shared->finish_refresh(options); }
    catch (const CliError& error) { rejected = error.code() == "file-changed-during-verification"; }
    fs::remove(options.root / "undelivered.js");
    expect(rejected, "missing event bypassed final membership verification");
    shared = refresh();
    const auto changed_path = options.root / "src/value.js";
    const auto original = read_file(changed_path);
    const auto original_time = fs::last_write_time(changed_path);
    expect(bool(shared->acquire(options)), "missing source baseline");
    write(changed_path, "export function value() { return 8; }\n");
    fs::last_write_time(changed_path, original_time);
    rejected = false;
    try { shared->finish_refresh(options); }
    catch (const CliError&) { rejected = true; }
    write(changed_path, original);
    expect(rejected, "same-size rewrite with restored mtime bypassed closing bytes");

    auto direct_before = generation_execution_count();
    expect(capture([&] { return run_check(options); }).first == 0, "direct check failed");
    expect(capture([&] { return run_vacuum(options, {"--strict"}); }).first == 0, "direct vacuum failed");
    expect(generation_execution_count() == direct_before + 2, "standalone audit reused preparation");
    before = generation_execution_count();
    const auto validation = capture([&] { return run_validate(options, options.profile_dir, {"--strict"}); });
    expect(validation.second.at("gates").size() == 7 && validation.second.at("summary").at("attempted") == 6,
           "aggregate validation skipped gates");
    expect(generation_execution_count() == before + 1 && validation.second.at("preparation").at("reuses") == 3,
           "aggregate strict validation did not share its expected generation");
    for (const auto& [path, bytes] : expected.files)
        expect(read_file(options.out_root / path) == bytes, "validation mutated the index");

    // A native publisher must stop before auditing later gates when its source
    // fence changes. Standalone validation above still attempts every gate.
    const auto inventory = observe_worktree(options);
    const auto source_before_cancel = read_file(options.root / "src/value.js");
    auto background = options;
    unsigned checkpoints = 0;
    background.validation_checkpoint = [&] {
        if (++checkpoints == 3)
            write(options.root / "src/value.js", "export function value() { return 8; }\n");
        require_worktree_stable(options, inventory);
    };
    before = generation_execution_count();
    bool cancelled = false;
    try { (void)capture([&] { return run_validate(background, options.profile_dir, {"--strict"}); }); }
    catch (const CliError& error) {
        expect(error.code() == "file-changed-during-verification", "publisher cancellation lost source-race classification");
        cancelled = true;
    }
    expect(cancelled && checkpoints == 3 && generation_execution_count() == before + 1,
           "superseded validation continued expensive later gates");
    for (const auto& [path, bytes] : expected.files)
        expect(read_file(options.out_root / path) == bytes, "cancelled validation mutated the index");
    write(options.root / "src/value.js", source_before_cancel);

    const auto invalidates = [&](auto mutate, auto restore) {
        auto current = std::make_shared<ValidationGeneration>(options);
        if (!current->acquire(options))
            throw std::runtime_error("negative baseline not reusable: " + current->metrics().dump());
        mutate();
        expect(!current->acquire(options) && current->metrics().at("invalidations") == 1,
               "changed dependencies reused old generation");
        auto fallback = options; fallback.validation_generation = current;
        expect(same_output(*validation_generated_output(fallback), generate_outputs(options.profile, options.root)),
               "fallback diverged from independent generation");
        restore();
    };
    const auto source = options.root / "src/value.js"; const auto bytes = read_file(source);
    const auto mtime = fs::last_write_time(source);
    invalidates([&] { write(source, "export function value() { return 8; }\n"); fs::last_write_time(source, mtime); },
                [&] { write(source, bytes); });
    invalidates([&] { write(options.root / "src/added.js", "export const added = 1;\n"); },
                [&] { fs::remove(options.root / "src/added.js"); });
    invalidates([&] { fs::remove(source); }, [&] { write(source, bytes); });
    invalidates([&] { fs::rename(source, options.root / "src/renamed.js"); },
                [&] { fs::rename(options.root / "src/renamed.js", source); });
    invalidates([&] { fs::remove(options.root / "target.bin"); },
                [&] { write(options.root / "target.bin", "present"); });
    invalidates([&] { write(options.root / "apps/CRM/metadata.json", "{}"); },
                [&] { fs::remove(options.root / "apps/CRM/metadata.json"); });
    const auto layout = options.root / "apps/CRM/screen/.positions";
    fs::create_directory(layout);
    invalidates([&] { write(layout / "panel.json", "{}"); },
                [&] { fs::remove(layout / "panel.json"); });
    fs::remove(layout);
    invalidates([&] { auto edited = profile; edited["summary"] = "new policy";
                     write(options.profile_dir / "generic-source.json", edited.dump()); },
                [&] { write(options.profile_dir / "generic-source.json", profile.dump()); });

    // A dependency newly added to source is absent from the published index.
    const auto readme = read_file(options.root / "README.md");
    write(options.root / "README.md", readme + "\n[new](new-target.bin)\n");
    invalidates([&] { write(options.root / "new-target.bin", "appeared"); },
                [&] { fs::remove(options.root / "new-target.bin"); });
    write(options.root / "README.md", readme);

    auto fresh = std::make_shared<ValidationGeneration>(options);
    expect(bool(fresh->acquire(options)), "binding baseline");
    auto foreign = options; foreign.root = base / "foreign-root";
    expect(!fresh->acquire(foreign), "foreign root reused");
    fresh = std::make_shared<ValidationGeneration>(options); fresh->acquire(options);
    foreign = options; foreign.out_root = base / "foreign-index";
    expect(!fresh->acquire(foreign), "foreign output reused");
    fresh = std::make_shared<ValidationGeneration>(options); fresh->acquire(options);
    foreign = options; foreign.profile.default_topic += "-changed-in-memory";
    expect(!fresh->acquire(foreign), "mutated effective profile reused cached config hash");
    ValidationGeneration tiny(options, 1);
    expect(bool(tiny.acquire(options)) && !tiny.acquire(options) &&
           tiny.metrics().at("retained_bytes") == 0 && tiny.metrics().at("fallback_reason") == "retained-byte-limit",
           "oversized result retained");

    // Reusing expected bytes never certifies the actual published bytes.
    options.validation_generation = std::make_shared<ValidationGeneration>(options);
    expect(capture([&] { return run_check(options); }).first == 0, "initial cached check");
    const auto artifact = options.out_root / kGeneratedDir / "documents.jsonl";
    const auto original_artifact = read_file(artifact);
    write(artifact, original_artifact + " ");
    expect(capture([&] { return run_check(options); }).first != 0, "cached check hid corrupt output");
    expect(!assess_index_freshness(options, true).current, "cached freshness hid corrupt output");
    auto plain = options; plain.validation_generation.reset();
    expect(capture([&] { return run_check(options); }).second == capture([&] { return run_check(plain); }).second,
           "corruption diagnostics differ");
    const auto manifest_path = options.out_root / kGeneratedDir / "manifest.json";
    const auto manifest_bytes = read_file(manifest_path);
    auto forged = parse_json_text(manifest_bytes, "manifest");
    for (auto& row : forged["generated_file_integrity"]["files"])
        if (row["path"] == (kGeneratedDir / "documents.jsonl").generic_string()) {
            row["bytes"] = original_artifact.size() + 1;
            row["content_hash"] = fnv1a64(original_artifact + " ");
        }
    write(manifest_path, forged.dump());
    expect(capture([&] { return run_check(options); }).first != 0 &&
           !assess_index_freshness(options, true).current, "self-consistent forged output bypassed expected bytes");
    write(manifest_path, manifest_bytes);
    write(artifact, original_artifact);

    // The actual manifest identity includes every byte after a mismatch,
    // even beyond the first block or past the end of the expectation.
    auto same_length = manifest_bytes;
    same_length.at(same_length.find('\n')) = ' ';
    for (const auto& altered : {same_length, manifest_bytes + std::string(131073, ' '),
                                std::string(65537, ' ') + manifest_bytes + "\t"}) {
        write(manifest_path, altered);
        const auto drift = assess_index_freshness(options, true);
        expect(!drift.current && drift.stale_files == 1 && drift.snapshot_id == fnv1a64(altered),
               "manifest comparison lost drift or stopped hashing at the first mismatch");
    }
    write(manifest_path, manifest_bytes);
    const auto restored = assess_index_freshness(options, true);
    expect(restored.current && restored.snapshot_id == fnv1a64(manifest_bytes),
           "manifest drift survived restoration of the exact bytes");

    // Change only whitespace, retaining both size and meaning. A parsed
    // manifest must not authorize an edit made during the source audit.
    write(manifest_path, manifest_bytes + " ");
    const auto revised = manifest_bytes + "\t";
    bool armed = false, edited = false, refused = false;
    auto doctor = options;
    doctor.validation_generation = ValidationGeneration::for_refresh(options, [&] {
        if (armed && !edited) {
            write(manifest_path, revised);
            edited = true;
        }
        return true;
    });
    doctor.validation_generation->start_refresh(doctor, observe_worktree(doctor));
    expect(bool(doctor.validation_generation->acquire(doctor)), "missing doctor baseline");
    armed = true;
    try { (void)inspect_generated_kb_health(doctor, true); }
    catch (const CliError& error) { refused = error.code() == "snapshot-integrity-failed"; }
    write(manifest_path, manifest_bytes);
    expect(edited && refused, "doctor accepted a replaced manifest during its source audit");
    expect(inspect_generated_kb_health(plain, true).counts.errors == 0, "doctor retained the changed manifest");
}
}
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const auto base = fs::temp_directory_path() / ("validation-generation-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try { test(base, argv[1]); fs::remove_all(base); std::cout << "validation generation boundaries passed\n"; return 0; }
    catch (const std::exception& error) { std::error_code ignored; fs::remove_all(base, ignored);
        std::cerr << error.what() << '\n'; return 1; }
}
