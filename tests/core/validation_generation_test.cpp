#include "context_internal.h"
#include "validation_generation.h"
#include "generation_admission.h"
#include "worktree_state.h"
#include "generated_io.h"
#include <chrono>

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
void test(const fs::path& base, const fs::path& registry) {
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
    expect(first && first->files == expected.files, "fresh expectation differs");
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
    auto shared = refresh();
    const auto opening = shared->start_refresh(options, observe_worktree(options));
    expect(opening == generation_fingerprint(options), "opening observation changed the fingerprint");
    const auto generation = shared->acquire(options);
    expect(generation && shared->acquire(options) == generation && shared->refresh_audit(options) &&
           shared->metrics().at("metadata_only_files") == 3 * count &&
           shared->metrics().at("verified_source_files") == 0, "intermediate gates repeated full reads");
    const auto evidence = shared->finish_refresh(options);
    expect(evidence && evidence->inventory.source_facts == observe_worktree(options).source_facts &&
           evidence->audit.scanned_files == count, "closing pass lost the audited inventory");
    expect(shared->metrics().at("full_passes") == 1 && shared->metrics().at("verified_source_files") == count &&
           !shared->acquire(options),
           "refresh did not finish with one independent byte check");
    const auto observed = [&] {
        auto input = std::make_unique<AuditedWorktree>();
        input->inventory = observe_worktree(options, &input->audit);
        return PublicationObservation{load_verified_snapshot(options.out_root), std::move(input)};
    };
    shared = refresh();
    expect(shared->start_qualification(options, observed()) == opening, "cold opening missed generation inputs");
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
        expect(validation_generated_output(fallback)->files == generate_outputs(options.profile, options.root).files,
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
