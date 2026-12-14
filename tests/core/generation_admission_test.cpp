#include "context_internal.h"
#include "generation_admission.h"
#include "snapshot_verification.h"
#include "generated_io.h"

#include <chrono>
#ifdef __APPLE__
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
           audit.scanned_files == 3 && audit.findings.size() == 1 &&
           audit.findings.front().path == "a-first.js" &&
           audit.findings.front().content_hash == observed.source_facts.at("a-first.js").content_hash,
           "shared text observation keeps the exact inventory and audited source binding");

    options.profile.source_fact_max_files = 2;
    const auto capped = observe_worktree(options);
    audit = {};
    const auto capped_audit = observe_worktree(options, &audit);
    expect(capped_audit.source_fact_capped_files == 1 && capped_audit.source_facts == capped.source_facts &&
           audit.scanned_files == 2 && audit.findings.size() == 1 && audit.findings.front().path == "a-first.js",
           "a cap audits the same sorted selection regardless of discovery order");

    // Cross both batch bounds, with a binary file and a large individual
    // read between small files. Cached classification must not skip the audit.
    options.profile.source_fact_max_files = 512;
    for (int i = 0; i < 280; ++i)
        write(options.root / "batch" / ("module-" + std::to_string(i)), "value = 1\n");
    write(options.root / "batch/empty", "");
    write(options.root / "batch/large", std::string(530 * 1024, ' '));
    write(options.root / "batch/another.data", std::string("x\0", 2));
    for (int attempt = 0; attempt < 2; ++attempt) {
        audit = {};
        const auto batched = observe_worktree(options, &audit);
        const auto ordinary = observe_worktree(options);
        expect(batched.source_facts == ordinary.source_facts && batched.documents == ordinary.documents &&
               batched.source_facts.size() == 285 && audit.scanned_files == 285 &&
               audit.findings.size() == 1 && audit.findings.front().path == "a-first.js",
               "batched observation lost a file, included binary data or bypassed the audit");
    }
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
    const auto output = generate_outputs(options.profile, options.root);
    shin::generated_io::publish_snapshot(options.out_root, kGeneratedDir, output.files);
    const auto lock = lock_index_for_read(options.out_root);
    const auto certificate = generation_fingerprint(options);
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
    expect(saved.snapshot_id == verified.snapshot_id && saved.manifest_content == verified.manifest_content,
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
    expect(observed_membership->verify_content_together(options, *copy, destination, &captured) ==
               expected_files.size() && captured && captured->inventory.source_facts == inventory.source_facts &&
               captured->inventory.documents == inventory.documents &&
               captured->audit.scanned_files == inventory.source_facts.size(),
           "closing audit omitted live sources or changed the joint byte count");
    copy->verify_observed_content(destination, load_verified_snapshot(destination.out_root), captured->inventory);
    expect(unavailable_observation->verify_content_together(options, *copy, destination, &captured) ==
               expected_files.size() && !captured, "lost observation returned a reusable source audit");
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
        const auto right = left->published_copy(options, destination);
        mutate();
        refuses([&] { left->verify_content_together(options, *right, destination); });
        captured = std::make_unique<AuditedWorktree>();
        refuses([&] { left->verify_content_together(options, *right, destination, &captured); });
        expect(!captured, "failed joint verification left an observation behind");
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
        test(base, argv[1]);
        automatic_audit(base, argv[1]);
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
