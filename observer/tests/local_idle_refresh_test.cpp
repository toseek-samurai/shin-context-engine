#include "shin/observer/local_project.h"
#include "shin/observer/local_query.h"
#include "shin/observer/local_worker.h"
#include "shin/observer/local_worker_process.h"
#include "shin/observer/local_service.h"
#include "shin/observer/local_rpc.h"
#include "context_internal.h"
#include "generated_snapshot.h"
#include "snapshot_verification.h"
#include "generated_io.h"
#include "../src/mcp_session_tools.h"
#include "source_discovery.h"
#include "source_glossary.h"
#include "incremental_sources.h"
#include "project_files.h"
#include "validation_generation.h"
#include "execution_io.h"
#include "../src/local_refresh_guard.h"
#include "../src/local_edit_index.h"
#include "../src/local_refresh_session.h"
#include "../src/local_refresh_deadline.h"
#include "../src/local_index_rebuild.h"
#include <atomic>
#include <chrono>
#include <fstream>
#include <future>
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
#ifdef __APPLE__
void private_segment_views(const fs::path& base) {
    namespace core = shin::context;
    const auto generated = base / core::kGeneratedDir, staging = base / "stage";
    fs::create_directories(generated);
    ensure_private_directory(staging, true);
    const auto facts = generated / "facts.jsonl", terms = generated / "terms.lex";
    const std::string first(1024 * 1024 + 1, 'x'), second(1024 * 1024 + 5, 'y');
    write(facts, first);
    write(terms, second);
    const bool supported = shin::generated_io::clone_staged_file(terms, staging / "probe");
    if (supported) fs::remove(staging / "probe");
    core::IncrementalSources input(digest);
    core::FactRow row;
    row.path = "module.cpp";
    std::vector<core::FactRow> rows{row};
    input.next[row.path].facts.bytes = first.size();
    input.plan_facts(rows);
    input.previous = std::move(input.next);
    const auto load = [&] {
        input.load_segments(base, first.size(), second.size(), digest(first), digest(second));
    };
    load();
    const auto occupied = staging / ".prior-segment";
    write(occupied, "untouched");
    check(input.share_segments(base, staging) == 0 && read_text(occupied, 128, false) == "untouched",
          "an occupied clone slot must not be reused or removed");
    fs::remove(occupied);
    const auto shared = input.share_segments(base, staging);
    check(shared == (supported ? first.size() + second.size() : 0) && fs::is_empty(staging),
          "private clones must be unnamed before use");
    // Mutating the old publication must never change or truncate a mapped view.
    write(facts, "short");
    fs::remove(terms);
    input.next[row.path] = {};
    {
        const auto plan = input.plan_facts(rows);
        check(plan.ranges.size() == 1 && plan.join({}) == first && input.previous_terms().bytes == second,
              "segment view followed a changed publication");
    }
    {
        const auto lease = input.previous_terms();
        input.release_segments();
        check(input.previous_terms().bytes.empty(), "released private copy still accessible");
        if (supported)
            check(lease.mapping && lease.bytes == second, "closing a clone invalidated a live dictionary view");
    }
    write(facts, first);
    write(terms, second);
    load();
    write(terms, std::string(second.size(), 'z'));
    check(input.share_segments(base, staging) == (supported ? first.size() : 0) &&
          input.previous_terms().bytes == second && fs::is_empty(staging),
          "a same-size replacement displaced verified bytes");
}
#endif

void retained_fact_ranges(const fs::path& base) {
    namespace core = shin::context;
    const auto generated = base / core::kGeneratedDir;
    fs::create_directories(generated);
    core::IncrementalSources input(digest);
    const auto row = [](const std::string& path) {
        core::FactRow result;
        result.path = path;
        return result;
    };
    // The first two owners form one contiguous run crossing 64 KiB.
    // Dropping c must never bridge its bytes, even between retained owners.
    const std::map<std::string, std::string> old{
        {"a", std::string(65535, 'a')}, {"b", "bb"}, {"c", "removed"},
        {"d", std::string(1024 * 1024 + 7, 'd')}, {"f", "tail"}};
    std::vector<core::FactRow> rows;
    std::string facts;
    for (const auto& [name, bytes] : old) {
        rows.push_back(row(name));
        input.next[name].facts.bytes = bytes.size();
        facts += bytes;
    }
    input.plan_facts(rows);
    input.previous = std::move(input.next);
    const std::string terms = "dictionary";
    write(generated / "facts.jsonl", facts);
    write(generated / "terms.lex", terms);
    core::VerifiedSnapshot captured;
    captured.out_root = base;
    captured.captured_facts = facts;
    captured.captured_terms = terms;
    const auto terms_path = (core::kGeneratedDir / "terms.lex").generic_string();
    const auto facts_path = (core::kGeneratedDir / "facts.jsonl").generic_string();
    captured.fingerprints[terms_path] = core::fingerprint_file(base / terms_path);
    captured.fingerprints[facts_path] = core::fingerprint_file(base / facts_path);
    captured.captured_facts.front() = '!';
    input.load_segments(base, facts.size(), terms.size(), digest(facts), digest(terms), &captured);
    check(input.previous_terms().bytes.empty(), "corrupt captured facts survived the independent seal");
    captured.captured_facts = facts;
    write(base / terms_path, std::string(terms.size(), 'x'));
    input.load_segments(base, facts.size(), terms.size(), digest(facts), digest(terms), &captured);
    check(input.previous_terms().bytes.empty(), "a changed dictionary was hidden by a retained snapshot");
    write(base / terms_path, terms);
    input.load_segments(base, facts.size(), terms.size(), digest(facts), digest(terms));
    core::SourceFactPathResult paths;
    paths.paths = {"a", "b", "d", "e", "f"};
    const auto expected = old.at("a") + old.at("b") + old.at("d") + "new" + old.at("f");
    const auto render = [&] {
        input.begin(paths);
        rows.clear();
        for (const auto& path : paths.paths) rows.push_back(row(path));
        const auto plan = input.plan_facts(rows);
        check(rows.size() == 1 && rows.front().path == "e" && plan.fresh_ids == std::vector<int>{3},
              "incorrect fresh owner after a deletion");
        input.next.at("e").facts.bytes = 3;
        check(plan.join("new") == expected, "retained facts crossed a gap or a read boundary");
        for (const auto* bad : {"ne", "new!"}) {
            bool rejected = false;
            try { (void)plan.join(bad); } catch (const std::logic_error&) { rejected = true; }
            check(rejected, "accepted missing or trailing fresh bytes");
        }
    };
    render();
#ifdef __APPLE__
    const auto stage = base / "stage";
    ensure_private_directory(stage, true);
    const bool supported = shin::generated_io::clone_staged_file(generated / "facts.jsonl", stage / "probe");
    if (supported) fs::remove(stage / "probe");
    check(input.share_segments(base, stage) == (supported ? facts.size() : 0) && fs::is_empty(stage),
          "mixed heap and private fact backing failed");
#endif
    write(generated / "facts.jsonl", "short");
    render();
    render();
}

void projected_fact_guards(const fs::path& base) {
    namespace core = shin::context;
    using Rows = std::vector<core::FactRow>;
    const std::string path = "lib/example.ts", facts = "previous fact bytes\n", terms = "prior terms";
    fs::create_directories(base / core::kGeneratedDir);
    write(base / core::kGeneratedDir / "facts.jsonl", facts);
    write(base / core::kGeneratedDir / "terms.lex", terms);
    core::SourceFactPathResult paths;
    paths.paths.push_back(path);
    Rows original(2);
    for (auto& row : original) {
        row.path = path;
        row.verification_level = "source-observed";
        row.record_type = "typescript-function";
        row.summary = "contract marker";
        row.topics = {"example"};
        row.identifier_terms = {"marker"};
    }
    original[0].id = "a";
    original[1].id = "b";
    core::IncrementalSources input(digest);
    const auto seed = [&](Rows rows) {
        input.release_segments();
        input.begin(paths);
        auto& file = input.next.at(path);
        file.extraction = std::make_shared<const std::string>("verified extraction");
        input.plan_facts(rows);
        file.facts.bytes = facts.size();
        input.previous = std::move(input.next);
        input.load_segments(base, facts.size(), terms.size(), digest(facts), digest(terms));
    };
    const auto project_rows = [&](Rows rows, bool eligible, bool document = false) {
        input.begin(paths);
        auto& file = input.next.at(path);
        file.extraction = input.previous.at(path).extraction;
        file.document_owner = document;
        std::reverse(rows.begin(), rows.end());
        const auto before = rows;
        input.project_sealed_facts(0, path, rows);
        check(eligible == !file.projection.empty() && rows.front().id == before.front().id &&
              (eligible ? rows.front().summary.empty() && rows.back().identifier_terms.empty() : rows == before),
              "unsafe early projection or changed extraction order");
        std::reverse(rows.begin(), rows.end());
        return rows;
    };
    for (const auto& kind : {"retool-workflow-block", "retool-workflow-edge", "source-text", "web-text"}) {
        auto late = original;
        for (auto& row : late) row.record_type = kind;
        seed(late);
        project_rows(late, false);
    }
    auto tied = original;
    tied.back().id = tied.front().id;
    seed(tied);
    project_rows(tied, false);

    seed(original);
    project_rows(original, false, true);
    auto changed = original;
    changed.back().topics.push_back("added");
    project_rows(changed, false);
    auto verified = project_rows(original, true);
    const auto plan = input.plan_facts(verified);
    check(verified.empty() && plan.ranges.size() == 1 && plan.join({}) == facts,
          "verified projection did not use the exact original bytes");
    const auto rejects = [&](auto mutate) {
        auto rows = project_rows(original, true);
        mutate(rows);
        try { input.plan_facts(rows); }
        catch (const core::CliError& error) {
            if (error.code() == "fact-generation-failed") return;
            throw;
        }
        throw std::runtime_error("modified projection authorized a stale segment");
    };
    rejects([](Rows& rows) { rows.clear(); });
    rejects([](Rows& rows) { ++rows.front().end_line; });
    rejects([](Rows& rows) { rows.back().title = "late decoration"; });
    rejects([](Rows& rows) { std::reverse(rows.begin(), rows.end()); });

    // Logical row numbers must include every sealed fact, even when the
    // graph and glossary need only a few rows from the middle of the file.
    Rows group(7, original.front());
    for (std::size_t i = 0; i < group.size(); ++i) {
        auto& row = group[i];
        row.evidence_kind = "implementation-source";
        row.id = std::to_string(i);
        row.record_type = "typescript-constant";
        row.line = static_cast<int>(i) + 1;
        row.status = "active";
        row.range_origin = "syntax";
    }
    group[1].record_type = "typescript-function";
    group[3].record_type = "typescript-syntax-incomplete";
    seed(group);
    auto kept = project_rows(group, true);
    check(kept.size() == 3 && kept[0].id == "1" && kept[1].id == "3" && kept[2].id == "6",
          "sealed owner lost a declaration, incomplete syntax evidence or its representative");
    auto left = group.front(), right = group.back();
    left.path = "a.ts";
    right.path = "z.ts";
    input.next[left.path].facts.bytes = 1;
    input.next[right.path].facts.bytes = 1;
    kept.insert(kept.begin(), left);
    kept.push_back(right);
    core::GeneratedRows full;
    full.facts = group;
    full.facts.insert(full.facts.begin(), left);
    full.facts.push_back(right);
    const auto layout = input.plan_facts(kept);
    check(layout.published_rows == 9 && input.reused_fact_rows == 7 && kept == Rows{left, right} &&
          layout.old_to_new == std::vector<int>{1, 2, 3, 4, 5, 6, 7} &&
          layout.fresh_ids == std::vector<int>{0, 8} && layout.join("LR") == "L" + facts + "R" &&
          core::render_document_row_index({}, &layout) == core::render_document_row_index(full),
          "compacted owner shifted a fresh row, posting or document range");
    const auto reject_compacted = [&](auto mutate) {
        auto rows = project_rows(group, true);
        mutate(rows);
        try { input.plan_facts(rows); }
        catch (const core::CliError& error) {
            if (error.code() == "fact-generation-failed") return;
            throw;
        }
        throw std::runtime_error("modified compact group authorized stale rows");
    };
    reject_compacted([](Rows& rows) { rows.erase(rows.begin()); });
    reject_compacted([](Rows& rows) { rows.back().line += 1; });
    reject_compacted([&](Rows&) { ++input.next.at(path).facts.count; });
    group[4].topics.push_back("changed-before-projection");
    project_rows(group, false);
}

void edit_observations(const fs::path& base, const fs::path& profiles) {
    namespace core = shin::context;
    const auto root = base / "editing";
    fs::create_directory(root);
    const std::string file = "tasks.ts", other = "jobs.ts";
    const std::string old = "export function ownerName() { return 17; }\n";
    const std::string fresh = "export function ownerName() { return 18; }\n";
    const auto row = Json{{"content_hash", core::fnv1a64(old)}, {"status", "scanned"}};
    LocalEditIndex::Bindings bindings{{file, &row}, {other, &row}};
    write(root / file, fresh);
    write(root / other, old);
    Config config;
    config.root = root;
    core::RuntimeOptions options;
    options.root = root; options.profile_dir = profiles;
    options.profile = core::make_profile("generic-source", profiles);
    const auto metadata = [&] { return digest(core::observe_worktree_metadata(options).payload); };
    std::string inventory = metadata();
    const auto edit_hash = [&](std::initializer_list<std::string> paths) {
        Json edits = Json::array();
        for (const auto& path : paths) edits.push_back(Json::array({path, core::fnv1a64(fresh)}));
        return digest(edits.dump());
    };
    std::string changed = edit_hash({file});
    LocalEditIndex::Observation observation{"base", inventory, changed, 8};
    LocalProjectRequest request;
    request.command = "query"; request.query = "Where is ownerName defined?";
    LocalEditIndex journal;
    const auto select = [&] { return journal.select(request, config, bindings, observation); };
    check(!select(), "missing native event manufactured a declaration");
    for (unsigned n = 0; n < 64; ++n) journal.note(file, false);
    const auto one = select();
    check(one && LocalEditIndex::token(one->snapshot), "repeated events lost the one edited definition");
    journal.verify(options, observation, *one);
    ++observation.epoch;
    const auto later = select();
    check(later && later->snapshot != one->snapshot, "journal-only token survived a new epoch");
    const auto reject_changed_tree = [&] {
        try { journal.verify(options, observation, *one); }
        catch (const Error& e) { return e.code == "project-updating"; }
        return false;
    };
    write(root / "extra.ts", old);
    check(reject_changed_tree(), "a missing event admitted a changed inventory");
    fs::remove(root / "extra.ts");
    write(root / ".shinignore", "tasks.ts\n");
    check(reject_changed_tree(), "new exclusion was ignored by edit verification");
    fs::remove(root / ".shinignore");
    // No journal event. Replacing a sibling with the same size and restoring
    // its modification time must still invalidate the edited declaration.
    const auto original_time = fs::last_write_time(root / other);
    fs::rename(root / other, base / "saved-job");
    write(root / other, fresh);
    fs::last_write_time(root / other, original_time);
    check(reject_changed_tree(), "a silent sibling replacement passed edit verification");
    fs::remove(root / other);
    fs::rename(base / "saved-job", root / other);
    for (auto query : {"Who calls ownerName?", "Where is ownerName defined in jobs.ts?",
                       "Where is ownerName defined and used?", "Where is the caller defined?"}) {
        request.query = query;
        check(!select(), "a different file or a relationship used the edited declaration");
    }
    request.query = "Where is ownerName defined?";
    write(root / other, fresh);
    const auto both = edit_hash({other, file});
    const auto now = metadata();
    observation = {"base", now, both, 9};
    check(!select(), "an incomplete journal matched the complete edit set");
    journal.note(other, false);
    check(!select(), "duplicate declaration silently picked a winner");
    request.query = "Where is ownerName defined in tasks.ts?";
    const auto scoped = select();
    check(scoped && scoped->snapshot != one->snapshot, "a scoped edit reused the old token");
    journal.verify(options, observation, *scoped);
    journal.note("folder", true);
    check(!select(), "directory uncertainty did not invalidate the journal");
    // A small edit set must not force named requests through the journal.
    // The same proof still needs every edit hint for an unscoped request.
    const auto combined = LocalEditIndex::content_proof(core::observe_worktree(options), both);
    check(LocalEditIndex::valid_proof(combined) && combined.size() == LocalEditIndex::max_proof_bytes &&
          !LocalEditIndex::valid_proof(combined.substr(0, combined.size() - 1)) &&
          !LocalEditIndex::valid_proof(combined + ":") &&
          !LocalEditIndex::valid_proof(std::string(LocalEditIndex::content_tag) + both + ":") &&
          !LocalEditIndex::valid_proof(std::string(LocalEditIndex::content_tag) + both + ":" + std::string(64, 'X')),
          "invalid combined proof framing");
    observation.edits = combined;
    const auto named = select();
    check(named && named->scoped, "small delta forced a named file through an uncertain journal");
    journal.verify(options, observation, *named);
    auto followup = request;
    followup.command = "read";
    followup.path = file;
    followup.snapshot = named->snapshot;
    ++observation.epoch;
    const auto repeated = journal.select(followup, config, bindings, observation);
    check(repeated && repeated->snapshot == named->snapshot, "late event retired an identical complete proof");
    journal.verify(options, observation, *repeated);
    const auto retired = [&](LocalEditIndex::Observation next) {
        try { (void)journal.select(followup, config, bindings, next); }
        catch (const Error& e) { return e.code == "source-snapshot-mismatch"; }
        return false;
    };
    auto different = combined;
    auto& first_digit = different.at(LocalEditIndex::content_tag.size());
    first_digit = first_digit == 'a' ? 'b' : 'a';
    check(retired({"replacement", now, combined, observation.epoch}), "follow-up escaped its base");
    check(retired({"base", inventory, combined, observation.epoch}), "follow-up escaped its inventory");
    check(retired({"base", now, different, observation.epoch}), "follow-up escaped its fingerprint proof");
    check(!journal.select(followup, config, bindings, {"base", now, both, observation.epoch}),
          "an uncertain journal replaced a full proof");
    request.query = "Where is ownerName defined?";
    check(!select(), "named-file proof vouched for an unscoped edit set");
    request.query = "Where is ownerName defined in tasks.ts?";
    observation.edits = both;
    LocalEditIndex overflow;
    overflow.note(file, false); overflow.note(other, false);
    for (int i = 0; i < 40; ++i) overflow.note("item" + std::to_string(i), false);
    check(!overflow.select(request, config, bindings, observation), "overflow retained a partial journal");

    // A separate proof can establish exactly one previously indexed file
    // even when the journal cannot describe the changes. It cannot prove
    // uniqueness across the tree or lend its token to a second file.
    for (int i = 0; i < 40; ++i) write(root / ("new" + std::to_string(i) + ".ts"), fresh);
    auto audited = core::observe_worktree(options);
    const auto all = LocalEditIndex::content_proof(audited);
    const auto meta = digest(core::worktree_metadata_payload(audited));
    check(all.starts_with(LocalEditIndex::content_tag), "missing broad inventory proof");
    observation = {"base", meta, all, 10};
    auto exact = overflow.select(request, config, bindings, observation);
    check(exact && exact->path == file, "explicit path was tied to the journal limit");
    auto classifications = core::take_project_classifications(root);
    overflow.verify(options, observation, *exact, {}, classifications.get());
    request.query = "Where is ownerName defined?";
    check(!overflow.select(request, config, bindings, observation), "broad changes proved a global definition");
    request.query = "Where is ownerName defined in new4.ts?";
    check(!overflow.select(request, config, bindings, observation), "new path gained rights from the observation");
    const auto refused = [&](const auto& candidate) {
        try { overflow.verify(options, observation, candidate, {}, classifications.get()); }
        catch (const Error& error) { return error.code == "project-updating"; }
        return false;
    };
    auto wrong = *exact;
    wrong.hash = core::fnv1a64(old);
    check(refused(wrong), "cached fingerprint replaced a fresh selected hash");
    audited.source_facts.at(other).content_hash = core::fnv1a64(old);
    const auto incorrect = LocalEditIndex::content_proof(audited);
    observation.edits = incorrect;
    check(refused(*exact), "mismatched sibling content passed the broad observation");
    audited.source_fact_capped_files = 1;
    check(LocalEditIndex::content_proof(audited).empty(), "capped input supplied a proof");
    observation.edits = all;
    fs::remove(root / "new2.ts");
    check(refused(*exact), "a silent removal survived full membership verification");
}

void checked_journal() {
    using namespace shin::context;
    IncrementalSources delta(shin::observer::digest);
    constexpr std::int64_t gap = 1LL << 34;
    std::int64_t id = gap;
    for (const auto* path : {"a", "b", "c", "e", "z"}) {
        auto& old = delta.previous[path];
        old.first = id;
        old.content_hash = path;
        old.sha256 = std::string(64, 'd');
        id += gap;
    }
    for (auto path : {"b", "d", "e"}) {
        delta.next[path].content_hash = path;
        delta.next[path].sha256 = std::string(64, 'd');
    }
    delta.next.at("e").sha256[0] = 'e';
    const SourceIndexPlan plan(delta, true);
    check(plan.incremental && plan.files.size() == 3 && plan.removed.size() == 3 &&
          plan.removed[0] == &delta.previous.at("a") && plan.removed[1] == &delta.previous.at("c") &&
          plan.removed[2] == &delta.previous.at("z"), "journal lost leading, middle or trailing deletes");
    check(plan.files[0].unchanged() && !plan.files[1].prior && !plan.files[2].unchanged() &&
          plan.files[2].prior == &delta.previous.at("e") && delta.next.at("d").first == gap * 3,
          "an insertion or a strong digest change reused an old segment");
    delta.previous.at("e").first = delta.previous.at("b").first + 1;
    const SourceIndexPlan fresh(delta, true);
    check(!fresh.incremental && fresh.removed.empty() &&
          std::none_of(fresh.files.begin(), fresh.files.end(), [](auto entry) { return entry.prior; }) &&
          delta.next.at("b").first < delta.next.at("d").first && delta.next.at("d").first < delta.next.at("e").first,
          "range exhaustion kept a partially usable journal");
}

void cached_observations() {
    namespace core = shin::context;
    core::IncrementalSources cache(digest);
    core::SourceFactPathResult paths;
    paths.paths = {"src/Example.java"};
    core::SourceFactSource original;
    original.path = paths.paths.front();
    original.byte_count = 300;
    original.content_hash = core::fnv1a64("selected bytes");
    const auto strong = digest("selected bytes");
    original.java_write_keys = 0x81000001u;
    original.behaviors = {{1, 3}, {1, (std::uint64_t{1} << 63) | 1}, {15, 7}};
    original.descriptions = {{5, "prepare invoice", {}}, {16, "prepare invoice", {}}};
    const auto store = [&](const core::SourceFactSource& source) {
        cache.begin(paths);
        auto& entry = cache.next.at(original.path);
        entry.sha256 = strong;
        entry.content_hash = original.content_hash;
        cache.remember(0, true, false, {}, std::vector<core::FactRow>(3), {}, source, 2);
        cache.finish();
        cache.previous = std::move(cache.next);
        check(bool(cache.previous.at(original.path).extraction), "missing stored observations");
    };
    const auto restore = [&](bool expected) {
        cache.begin(paths);
        core::SourceFactSource file;
        file.path = original.path;
        file.byte_count = original.byte_count;
        file.content_hash = original.content_hash;
        std::vector<core::FactRow> rows;
        core::SourceRelationInputs links;
        std::size_t chunks = 0;
        check(cache.reuse(0, paths, strong, file, true, false, rows, links, chunks) == expected,
              "invalid projection hit or valid projection miss");
        if (expected) {
            check(file.java_write_keys == original.java_write_keys && file.behaviors == original.behaviors &&
                  file.descriptions.size() == 2 && file.descriptions.back().line == 16 &&
                  file.descriptions.back().words == "prepare invoice" && rows.size() == 3 && chunks == 2,
                  "projection lost ordered, repeated or high-bit observations");
        } else {
            check(!file.java_write_keys && file.descriptions.empty() && file.behaviors.empty() && rows.empty() &&
                  !cache.next.at(file.path).extraction, "partial projection escaped a failed decode");
        }
    };
    store(original);
    restore(true);
    auto& record = cache.previous.at(original.path).extraction;
    record = std::make_shared<const std::string>(record->substr(0, record->size() - 1));
    restore(false);
    auto bad = original;
    bad.behaviors.back().first = 0;
    store(bad);
    restore(false);
    bad = original;
    std::reverse(bad.behaviors.begin(), bad.behaviors.end());
    store(bad);
    restore(false);
    bad = original;
    bad.descriptions.resize(core::kDescriptionsPerFile + 1, original.descriptions.front());
    store(bad);
    restore(false);
}

void candidate_reads(const fs::path& base, const fs::path& profiles) {
    namespace core = shin::context;
    const auto request = project(base, profiles, "read-handoff", 29);
    const auto root = request.root;
    const auto workspace = request.home / "projects" / digest(root.string());
    fs::create_directory(root / "src");
    const std::string path = "src/labels.txt", original = "account labels\n";
    write(root / path, original);
    write(root / "tsconfig.json", R"({"compilerOptions":{"baseUrl":"."}})");
    const std::string view = "// Displays the account view\nexport function renderAccount(value: string) {\n"
                             "  return value.trim().split(',').filter(Boolean);\n}\n";
    write(root / "view.ts", view);
    write(root / "view.test.ts", "import { renderAccount } from './view';\n"
          "test('renders the account view', () => { expect(renderAccount('')).toBe(42); });\n");
    LocalRefreshWorker worker;
    current(worker, request);
    core::RuntimeOptions options;
    options.root = root;
    options.out_root = workspace / "index";
    options.profile_dir = profiles;
    options.profile = core::make_profile("generic-source", profiles);
    options.incremental_sources = std::make_shared<core::IncrementalSources>(digest);
    const auto receipt = StateStore(workspace / "qualification", false).load();
    check(receipt && receipt->contains("source_image_seal"), "missing candidate fixture seal");
    const auto lock = core::lock_index_for_read(options.out_root);
    auto captured = core::load_refresh_snapshot(options.out_root, 256U << 20, 256U << 20, {}, true);
    check(!captured.captured_facts.empty() && !captured.captured_terms.empty(),
          "writer did not capture both segments from the verified load");
    const auto lex = captured.captured_terms;
    core::SourceDiscoveryIndex::seed_update(options, workspace / "observer/source-cache",
        receipt->at("snapshot_id"), receipt->at("source_image_seal"), &captured);
    auto& prior = *options.incremental_sources;
    check(prior.seed && prior.previous.contains(path), "missing sealed extraction");
    check(captured.captured_facts.empty() && captured.captured_terms.empty() && prior.previous_terms().bytes == lex,
          "writer reopened the old publication or lost the captured dictionary");
    core::CandidateReads reads(digest);
    core::DoctorSourceAudit audit;
    auto observe = [&] {
        audit = {};
        const auto inventory = core::observe_worktree(options, &audit, {}, nullptr, &reads);
        check(audit.scanned_files == inventory.source_facts.size(), "candidate omitted an opening read");
    };
    observe();
    const auto entry = reads.find(root, path, 0);
    check(entry && entry->sha256 == digest(original) && entry->content_hash == core::fnv1a64(original) &&
          !reads.find(base, path) && !reads.find(root, "absent", 1), "candidate digest crossed an input boundary");
    for (const auto& [name, file] : prior.previous) {
        const auto wrong = reads.find(root, name, audit.scanned_files + 1);
        check(wrong && wrong->content_hash == file.content_hash && wrong->sha256 == file.sha256 &&
              wrong->metadata == core::file_metadata(root / name), "candidate ordinal changed the digest or stamp");
    }
    const auto generate = [&] {
        const auto staged = core::generate_outputs(options.profile, root, nullptr, &prior, [&] { return &reads; });
        check(staged.files == core::generate_outputs(options.profile, root).files,
              "candidate used a different source or skipped a text dependency");
        return reads.reused_files;
    };
    const auto old = entry->metadata;
    if (core::SourceReadBatch::supports_recheck()) {
        const core::SourceReadBatch batch(root);
        check(batch.recheck(path, old) && !batch.recheck("../src/labels.txt", old) &&
              !core::SourceReadBatch(root, core::SourceReadBatch::Purpose::execution).recheck(path, old),
              "candidate recheck escaped its observation scope");
        fs::create_directory_symlink(root / "src", root / "alias");
        fs::create_symlink(root / path, root / "other.txt");
        check(!batch.recheck("alias/labels.txt", old) && !batch.recheck("other.txt", old),
              "candidate followed a link to the same source identity");
        fs::remove(root / "alias");
        fs::remove(root / "other.txt");
    }
    const auto saved = generate();
    check(!reads.find(root, path) && generate() == 0, "candidate observation survived a second generation");
    const bool supported = core::SourceReadBatch::supports_recheck();
    check(supported ? saved == audit.scanned_files - 1 : saved == 0,
          "only the module configuration must be reopened on a complete handoff");
    if (supported) {
        using M = LocalChanges::Membership;
        LocalChanges watch({root}, [](const fs::path& p, bool) { return p.filename() == "late.txt"; });
        watch.flush();
        const auto epoch = watch.sequence();
        const auto clean = core::generate_outputs(options.profile, root).files;
        const auto owner = std::this_thread::get_id();
        for (auto first : {M::timed_out, M::pending, M::unavailable, M::changed, M::quiet}) {
            for (auto next : {M::quiet, M::changed, M::unavailable, M::timed_out, M::pending}) {
                observe();
                unsigned calls = 0;
                const auto supply = stage_candidate_reads(reads, watch, epoch, [&](LocalChanges::DrainBudget budget) {
                    check(std::this_thread::get_id() == owner && budget == LocalChanges::DrainBudget::half,
                          "staging escaped its thread or spent the full wait twice");
                    return ++calls == 1 ? first : next;
                });
                check(calls == 1, "staging retried before doing independent work");
                const auto staged = core::generate_outputs(options.profile, root, nullptr, &prior, supply);
                const bool retry = first == M::timed_out || first == M::pending;
                const bool allowed = first == M::quiet || (retry && next == M::quiet);
                check(calls == (retry ? 2u : 1u) && reads.reused_files == (allowed ? saved : 0) &&
                      staged.files == clean, "incomplete delivery supplied a read or changed candidate output");
            }
        }
        observe();
        for (auto first : {M::pending, M::quiet}) {
            const auto before = watch.sequence();
            unsigned calls = 0;
            auto supply = stage_candidate_reads(reads, watch, before, [&](auto) {
                return ++calls == 1 ? first : M::quiet;
            });
            write(root / "late.txt", "late event");
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            do {
                watch.flush();
                if (watch.sequence() != before) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (std::chrono::steady_clock::now() < deadline);
            check(watch.healthy() && watch.sequence() != before && !supply() && calls == 1,
                  "staging rebased its epoch across an edit");
            fs::remove(root / "late.txt");
            watch.flush();
        }
    }
    const auto fresh = core::build_source_fact_rows(options.profile, root);
    const auto observed = [&](const char* name) -> const core::SourceFactSource& {
        const auto it = std::find_if(fresh.sources.begin(), fresh.sources.end(),
            [&](const auto& item) { return item.path == name; });
        check(it != fresh.sources.end(), "fixture file not observed");
        return *it;
    };
    check(!observed("view.ts").behaviors.empty() && !observed("view.ts").descriptions.empty() &&
          !observed("view.test.ts").descriptions.empty() &&
          observed("view.test.ts").descriptions.front().subject == "renderAccount",
          "fixture did not exercise both observation types and a test subject");
    // A structurally valid record with wrong ranking evidence must not
    // become the reference for the independent, pinned generation.
    core::SourceFactPathResult single;
    single.paths = {"view.ts"};
    single.candidate_file_count = 1;
    core::IncrementalSources control(digest);
    control.begin(single);
    auto& file = control.next.at("view.ts");
    file.sha256 = digest(view);
    file.content_hash = observed("view.ts").content_hash;
    auto wrong = observed("view.ts");
    wrong.descriptions.front().words = "stale observation";
    wrong.behaviors.clear();
    const auto reference = core::build_source_fact_rows(options.profile, root, single);
    control.remember(0, false, false, {}, reference.rows, {}, wrong, 0);
    control.finish();
    control.previous = std::move(control.next);
    control.begin(single);
    const auto verified = core::build_source_fact_rows(options.profile, root, single, &control);
    check(control.reused() == 1 && verified.sources.size() == 1 &&
          verified.sources.front().behaviors == observed("view.ts").behaviors &&
          verified.sources.front().descriptions.size() == observed("view.ts").descriptions.size() &&
          verified.sources.front().descriptions.front().words == observed("view.ts").descriptions.front().words,
          "independent read kept cached observations instead of deriving them from current bytes");
    // Same-size edits to prose and behavior must invalidate the entire entry.
    auto changed_view = view;
    changed_view.replace(view.find("Displays"), 8, "Prepares");
    changed_view.replace(view.find("trim()"), 6, "copy()");
    write(root / "view.ts", changed_view);
    observe();
    check(generate() + unsigned(supported) == saved, "changed observation reused a sealed projection");
    write(root / "view.ts", view);
    observe();
    check(generate() == saved, "restored bytes failed to reproduce glossary and graph");
    const auto original_time = fs::last_write_time(root / path);
    observe();
    const auto replacement = root / "replaced.tmp";
    write(replacement, "account limits\n");
    fs::last_write_time(replacement, original_time);
    fs::remove(root / path);
    fs::rename(replacement, root / path);
    check(!core::SourceReadBatch(root).recheck(path, old), "replaced file passed a restored timestamp");
    bool refused = false;
    try { (void)generate(); } catch (const core::CliError&) { refused = true; }
    check(refused == supported, "stale extraction survived a named file replacement");
    check(!reads.find(root, path), "aborted extraction kept a provisional digest");
    observe();
    const auto edited = generate();
    check(edited + unsigned(supported) == saved, "changed content borrowed a prior extraction");
    write(root / ".shinignore", path + "\n");
    observe();
    check(!reads.find(root, path), "new exclusions retained an old digest");
    const auto without = core::observe_worktree(options, nullptr, {}, nullptr, &reads);
    check(!reads.find(root, "README.md") && !without.source_facts.contains(path),
          "a fingerprint-only observation supplied staging reads");
}

void incremental_refresh(const fs::path& base, const fs::path& profiles) {
    checked_journal();
    cached_observations();
    candidate_reads(base, profiles);
    edit_observations(base, profiles);
    retained_fact_ranges(base / "retained");
    projected_fact_guards(base / "projected");
#ifdef __APPLE__
    private_segment_views(base / "segments");
#endif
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
            check(segments.next.at("quota.cpp").projection.empty() != eligible &&
                  segments.next.at("README.md").projection.empty(),
                  "only a verified source-only group can release its payload early");
        };
        probe(facts_hash, terms_hash, true);
        auto validating = options;
        validating.incremental_sources = std::make_shared<core::IncrementalSources>(digest);
        auto& prior = *validating.incremental_sources;
        prior.previous = segments.previous;
        prior.load_segments(options.out_root, facts, terms, facts_hash, terms_hash);
        check(!prior.previous_terms().bytes.empty(), "validation fixture lost its input");
        auto validation = core::ValidationGeneration::for_refresh(validating, [] { return true; });
        validation->start_refresh(validating, core::observe_worktree(validating));
        check(prior.previous_terms().bytes.empty() && prior.reused_fact_rows &&
              prior.facts_sha256 == facts_hash && prior.terms_sha256 == terms_hash,
              "opening kept the previous segments or lost its new seal");
        const auto expected = validation->acquire(validating);
        check(expected && std::ranges::equal(expected->files, clean.files, [](const auto& a, const auto& b) {
                  return a.first == b.first && a.second.plain() == b.second;
              }) && validation->finish_refresh(validating),
              "early segment release changed validation or lost the closing audit");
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
        check(work.at("validation_full_passes").get<unsigned>() * work.at("source_files").get<unsigned>() ==
              work.at("validation_verified_source_files").get<unsigned>(),
              "full validation passes and actual reads disagree");
        if (work.at("validation_metadata_only_files") > 0) {
            const auto& freshness = work.at("validation_freshness_ms");
            for (const auto* key : {"checkpoint", "comparison", "release", "before", "bytes", "after"})
                check(freshness.at(key).is_number() && freshness.at(key) >= 0, "incomplete freshness measurement");
            for (const auto* key : {"input_select_ms", "input_extract_ms", "input_assemble_ms",
                                    "input_fence_ms", "input_render_ms", "input_admit_ms"})
                check(work.at(key).is_number() && work.at(key) >= 0, "missing independent input timing");
        }
        check(work.contains("input_user_ms") == work.contains("input_system_ms"),
              "incomplete process CPU sample");
        const auto measured = work.at("source_membership_ms").get<double>() +
            work.at("source_inputs_ms").get<double>() + work.at("source_outputs_ms").get<double>();
        check(measured <= work.at("source_freshness_ms").get<double>() + 0.01 &&
              work.at("qualification_freshness_ms").is_number(),
              "refresh lost or double counted admission and doctor timings");
        if (full) {
            check(work.at("retained_term_bytes") == 0 && work.at("retained_term_records") == 0 &&
                  work.at("reused_binding_segments") == 0 && work.at("retained_source_descriptors") == 0 &&
                  work.at("retained_source_segments") == 0 && work.at("reused_fact_segments") == 0 &&
                  work.at("copied_term_records") == 0 && work.at("candidate_reused_bytes") == 0 &&
                  work.at("candidate_reused_files") == 0 && work.at("candidate_saved_reads") == 0 &&
                  work.at("publication_cloned_files") == 0 && work.at("validation_metadata_only_files") == 0,
                  "unsealed input enabled incremental validation or publication");
        }
        const auto expected = core::generate_outputs(options.profile, options.root);
        check(work.at("source_transfer_walks") == 4 &&
              work.at("source_transfer_joint_bytes") == (full ? 0 : expected.generated_bytes),
              "cache transfer skipped a fence or accounted a different destination");
        for (const auto& [path, bytes] : expected.files)
            check(read_text(options.out_root / path, 256U * 1024 * 1024, false) == bytes,
                  "incremental artifact differs from a clean generation");
        core::SourceDiscoveryIndex cached(options, cache), clean(options);
        const auto got = cached.query(options, queries), wanted = clean.query(options, queries);
        check(got.at("cache").at("status") == "restored", "unreadable cache hid behind an automatic rebuild");
        for (const auto* key : {"snapshot_id", "files", "source_bytes", "chunks", "fallback_chunks",
                                "indexed_text_bytes"})
            check(got.at(key) == wanted.at(key), "incremental index counters differ from clean build");
        for (std::size_t n = 0; n < queries.size(); ++n)
            check(got.at("results")[n].at("candidates") == wanted.at("results")[n].at("candidates"),
                  "incremental ranking, ranges or scores differ from a clean build");
        // Reuse postings after the sparse, incrementally updated publication
        // has served every query once. Compare against a fresh dense build.
        const std::vector<std::string> reversed(queries.rbegin(), queries.rend());
        const auto warm = cached.query(options, reversed);
        for (std::size_t i = 0; i < queries.size(); ++i)
            check(warm.at("results")[queries.size() - 1 - i].at("candidates") == wanted.at("results")[i].at("candidates"),
                  "warm source postings crossed queries or retained an obsolete file");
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
    check(work.at("retained_term_records") > 0 && work.at("retained_term_bytes") > 0 &&
          work.at("retained_term_records") <= work.at("copied_term_records"),
          "incremental merge did not retain complete verified records");
    check(work.at("source_reused_files") == 5, "inserting between equal scores reindexed unchanged sources");
    check(work.at("retained_source_segments").get<unsigned>() >= 3 &&
          work.at("reused_fact_segments").get<unsigned>() >= 2 &&
          work.at("reused_fact_rows").get<unsigned>() > 0 && work.at("reused_fact_bytes").get<unsigned>() > 0 &&
          work.at("remapped_fact_postings").get<unsigned>() > 0,
          "an insertion must keep unaffected slices and rebase their lexical references");
    // Interleave changed ranges with retained ones, including a multi-row
    // owner. The term IDs and the document row index must still use full IDs.
    write(request.root / "b.ts", "export const addedBefore = 1;\nexport function newTrigger() { return addedBefore; }\n");
    write(request.root / "t.ts", "export const addedAfter = 2;\n");
    work = compare();
    check(work.at("reused_fact_segments").get<unsigned>() >= 2 &&
          work.at("remapped_fact_postings").get<unsigned>() > 0, "mixed ranges bypassed segment reuse");
    fs::remove(request.root / "b.ts");
    fs::remove(request.root / "t.ts");
    compare();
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
    // A body edit keeps the export surface and the importer intact. The
    // current declaration's range must still replace the old one.
    write(request.root / "panel.tsx", "export default function QuotaPanel() {\n  return <main />;\n}\n");
    work = compare();
    check(has_panel() && work.at("reused_binding_segments").get<unsigned>() >= 1 &&
          work.at("retained_source_descriptors").get<unsigned>() >= 1,
          "a body edit rebuilt unchanged bindings or lost the JSX consumer");
    write(request.root / "panel.tsx", "export default function QuotaPanel() { return <div />; }\n");
    compare();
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
    work = compare();
    check(!has_panel() && work.at("reused_binding_segments") == 0,
          "a changed re-export retained the old declaration or a stale binding");
    // The caller itself stays unchanged. A direct C++ edge stores the
    // location of its target, so even a line shift in another translation
    // unit must invalidate that binding. Compare every artifact each time.
    write(request.root / "dispatch.hpp", "int drawFrame();\n");
    write(request.root / "dispatch.cpp", "#include \"dispatch.hpp\"\nint drawFrame() { return 1; }\n");
    write(request.root / "canvas.cpp", "#include \"dispatch.hpp\"\nint paint() { return drawFrame(); }\n");
    compare();
    write(request.root / "dispatch.cpp", "#include \"dispatch.hpp\"\nint drawFrame() { return 2; }\n");
    check(compare().at("reused_binding_segments").get<unsigned>() > 0, "unchanged call sites were not reused");
    write(request.root / "dispatch.cpp", "#include \"dispatch.hpp\"\n\nint drawFrame() { return 2; }\n");
    check(compare().at("reused_binding_segments") == 0, "a C++ site kept an obsolete target range");
    write(request.root / "dispatch.hpp", "int drawAnotherFrame();\n");
    check(compare().at("reused_binding_segments") == 0, "a missing prototype retained an old call");
    // Changing a factory target affects callers in a different module,
    // even though its exported name and the two classes stay the same.
    write(request.root / "factory.ts", "export class A { run() {} }\nexport class B { run() {} }\n"
                                       "export function make() { return new A(); }\n");
    write(request.root / "client.ts", "import {make} from './factory';\nexport function play() { make().run(); }\n");
    compare();
    write(request.root / "factory.ts", "export class A { run() {} }\nexport class B { run() {} }\n"
                                       "export function make() { return new B(); }\n");
    check(compare().at("reused_binding_segments") == 0, "a changed factory kept a previous dispatch target");
    // Replace the same row across multiple FTS5 runs. A restored image
    // must agree with a clean build even before a full compaction.
    const auto token = "sk-" + std::string(64, 'Q');
    const auto style = request.root / "colors.css";
    const std::vector<std::string> colors{"removedMarker", "ocherwash", "pinewash", "skywash", "currentMarker"};
    for (const auto& color : colors) {
        const auto rule = color == colors.back() ? "content: \"" + token + "\"" : "color: inherit";
        write(style, "/* quotaLimit */\n." + color + " { " + rule + "; }\n");
        compare();
        core::SourceDiscoveryIndex cached(options, cache), clean(options);
        const auto got = cached.query(options, colors), wanted = clean.query(options, colors);
        check(got.at("cache").at("status") == "restored", "multi-run index needed a rebuild");
        for (std::size_t n = 0; n < colors.size(); ++n) {
            const auto& hits = got.at("results")[n].at("candidates");
            check(hits == wanted.at("results")[n].at("candidates") &&
                  (colors[n] == color ? !hits.empty() && hits.front().at("path") == "colors.css" : hits.empty()),
                  "incremental postings lost a replacement or retained an old revision");
        }
    }
    // Change SQLite's user_version without damaging the database. A valid
    // SQLite file with the wrong digest must never supply extraction results.
    for (const auto& file : fs::directory_iterator(cache)) {
        if (file.path().extension() != ".sqlite") continue;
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
    write(source, "int quotaLimit() { return 26; }\n");
    race("candidate-build", request.root / "z.ts", "export const TwinMarker = 27;\n");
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

#ifdef __APPLE__
void delayed_first_selection(const fs::path& base, const fs::path& profiles) {
    using namespace std::chrono_literals;
    namespace core = shin::context;
    const auto request = project(base, profiles, "selection-admission", 73);
    std::promise<void> entered, resume;
    auto released = resume.get_future().share();
    std::atomic<bool> armed{false};
    LocalChanges blocker({request.root}, [&](const auto&, bool) {
        if (armed.exchange(false)) { entered.set_value(); released.wait_for(5s); }
        return false;
    });
    auto init = payload(request);
    init.erase("worktree");
    init["schema_version"] = "shin.local-resident.v1";
    init["retain_on_change"] = true;
    LocalResidentWorker reader(init);
    blocker.flush();
    armed = true;
    const std::string fresh = "int quotaLimit() { return 82; }\n";
    write(request.root / "quota.cpp", fresh);
    check(entered.get_future().wait_for(5s) == std::future_status::ready, "reader delivery did not pause");
    core::RuntimeOptions options;
    options.root = request.root;
    options.profile_dir = profiles;
    options.profile = core::make_profile("generic-source", profiles);
    auto query = local_rpc::reply("edit-test");
    query.update({{"root", request.root.string()}, {"command", "query"}, {"path", ""}, {"record", ""},
        {"snapshot", ""}, {"query", "Where is quotaLimit defined?"}, {"refresh_selection", true},
        {"selection_inventory", digest(core::observe_worktree_metadata(options).payload)},
        {"selection_edits", digest(Json::array({Json::array({"quota.cpp", core::fnv1a64(fresh)})}).dump())}});
    const auto send = [&] { return parse_json(reader.execute(query.dump(), std::chrono::steady_clock::now()).payload); };
    const auto early = send();
    // The edited-file event has not reached the reader yet. A scheduling
    // checkpoint here can only come from the admission inventory, before
    // looking up the edited declaration. Simulate elapsed time without a
    // slow fixture or a longer execution deadline.
    auto queued = query;
    queued["check_edit_waiters"] = true;
    unsigned admission_checks = 0;
    const auto waiting = reader.execute(queued.dump(), std::chrono::steady_clock::now() - 1s,
        [&](const Json& notice, auto) {
            ++admission_checks;
            check(notice == Json{{"kind", "edit-checkpoint"}, {"request_id", "edit-test"}},
                  "admission checkpoint disclosed selection data");
            return Json{{"request_id", "edit-test"}, {"yield", true}};
        });
    // A pending drain still requires a complete new comparison when the
    // service declines the yield. A scheduling reply cannot verify a tree.
    queued["selection_inventory"] = std::string(64, '0');
    unsigned resumed_checks = 0;
    const auto mismatched = reader.execute(queued.dump(), std::chrono::steady_clock::now() - 1s,
        [&](const Json&, auto) {
            ++resumed_checks;
            return Json{{"request_id", "edit-test"}, {"yield", false}};
        });
    // Drain the original, already accounted for write inside the admission
    // walk. There is no second write. The old attempt must yield no evidence
    // and the next one must verify the same observation from scratch.
    auto scoped = query;
    scoped["query"] = "Where is quotaLimit defined in quota.cpp?";
    scoped["selection_edits"] = LocalEditIndex::content_proof(core::observe_worktree(options));
    scoped["check_edit_waiters"] = true;
    unsigned drains = 0;
    const auto interrupted_frame = reader.execute(scoped.dump(), std::chrono::steady_clock::now() - 1s,
        [&](const Json&, auto) {
            ++drains;
            resume.set_value();
            blocker.flush();
            return Json{{"request_id", "edit-test"}, {"yield", false}};
        });
    check(drains == 1 && interrupted_frame.reusable && parse_json(interrupted_frame.payload) ==
          Json{{"kind", "selection-interrupted"}, {"request_id", "edit-test"}, {"reusable", true}},
          "a late notification retired the ticket or delivered provisional evidence");
    scoped.erase("check_edit_waiters");
    const auto retry = parse_json(reader.execute(scoped.dump(), std::chrono::steady_clock::now()).payload);
    check(retry.at("response").at("result").at("source_context").get<std::string>().find("return 82;") != std::string::npos,
          "a new admission did not independently verify the scoped edit");
    check(early.at("kind") == "selection-busy" && !early.contains("response"),
          "delayed notification spent the only selection attempt before admission");
    check(admission_checks == 1 && waiting.reusable && parse_json(waiting.payload) ==
          Json{{"kind", "selection-deferred"}, {"request_id", "edit-test"}, {"reusable", true}},
          "a slow admission inventory held the reader past a waiting peer");
    check(resumed_checks == 1 && mismatched.reusable && parse_json(mismatched.payload) ==
          Json{{"kind", "selection-pending"}, {"request_id", "edit-test"}, {"reusable", true}},
          "a scheduling decision replaced the admission inventory check");
    const auto response = send();
    check(response.at("kind") == "response" && response.at("response").at("ok") == true &&
          response.at("response").at("result").at("source_context").get<std::string>().find("return 82;") != std::string::npos,
          "a delivered event did not admit the same query with verified new bytes");

    // Exercise a late scheduling decision without sleeping for a busy disk.
    // No intermediate reply can expose the provisional body or its token.
    query["check_edit_waiters"] = true;
    const auto slow = [&](bool yield) {
        int calls = 0;
        const auto result = reader.execute(query.dump(), std::chrono::steady_clock::now() - 1s,
            [&](const Json& notice, auto) {
                ++calls;
                check(notice == Json{{"kind", "edit-checkpoint"}, {"request_id", "edit-test"}},
                      "edit checkpoint disclosed provisional evidence");
                return Json{{"request_id", "edit-test"}, {"yield", yield}};
            });
        check(calls == 1 && result.reusable, "missing or repeated edit checkpoint");
        return parse_json(result.payload);
    };
    check(slow(false).at("response").at("ok") == true, "no peer should restart a slow audit");
    const auto deferred = slow(true);
    check(deferred.at("kind") == "selection-deferred" && !deferred.contains("response"),
          "a deferred audit delivered provisional evidence");
    // Deliver a second edit while the reader is inside its inventory walk.
    // Refusing to yield cannot authorize the bytes from the preceding epoch.
    unsigned interrupted = 0;
    const auto changed = reader.execute(query.dump(), std::chrono::steady_clock::now() - 1s,
        [&](const Json&, auto) {
            ++interrupted;
            write(request.root / "quota.cpp", "int quotaLimit() { return 84; }\n");
            blocker.flush();
            return Json{{"request_id", "edit-test"}, {"yield", false}};
        });
    const auto pending = parse_json(changed.payload);
    check(interrupted == 1 && changed.reusable && pending.at("kind") == "selection-pending" &&
          !pending.contains("response"), "an edit during selection disclosed the previous file");
    query.erase("check_edit_waiters");
    write(request.root / "quota.cpp", "int quotaLimit() { return 83; }\n");
    check(send().at("kind") == "selection-pending", "a resumed audit trusted the old edited bytes");
}

void delayed_reader_open(const fs::path& base, const fs::path& profiles, const std::string& boundary, bool edit) {
    using namespace std::chrono_literals;
    auto request = project(base, profiles, boundary + (edit ? "-edit" : "-idle"), 73);
    ensure_private_directory(request.root / "node_modules", true);
    const auto source = request.root / "quota.cpp";
    const auto stamp = fs::last_write_time(source);
    std::promise<void> entered, resume;
    const auto released = resume.get_future().share();
    std::atomic<bool> armed{false};
    LocalChanges blocker({request.root}, [&](const auto&, bool) {
        if (armed.exchange(false)) { entered.set_value(); released.wait(); }
        return false;
    });
    blocker.flush();
    auto attempt = std::async(std::launch::async, [&] {
        std::shared_ptr<LocalQuerySession> reader;
        request.command = "status";
        request.query_session = &reader;
        bool paused = false;
        request.maintenance_progress = [&](const std::string& stage) {
            if (stage != boundary || paused) return;
            armed.store(true);
            write(request.root / "node_modules/ignored.js", "ignored");
            paused = entered.get_future().wait_for(3s) == std::future_status::ready;
            if (edit) {
                write(source, "int quotaLimit() { return 74; }\n");
                fs::last_write_time(source, stamp);
            }
        };
        try {
            (void)local_project(request);
        } catch (const Error& error) {
            if (paused && edit && !reader && error.code == "project-updating") return;
            throw;
        }
        check(paused && !edit && reader && reader->observed_unchanged(),
              "delayed startup failed to distinguish an ignored event from an edit");
        request.maintenance_progress = {};
        request.query_session = nullptr;
        request.command = "query";
        request.query = "quotaLimit";
        request.diagnostic = true;
        const auto answer = reader->execute(request);
        check(answer.at("source_context").get<std::string>().find("return 73;") != std::string::npos &&
              answer.at("notification_wait_ms").at("admission").at("inventory") > 0 &&
              answer.at("notification_wait_ms").at("final").at("inventory") > 0,
              "the first query borrowed startup verification");
    });
    const auto completed = attempt.wait_for(6s);
    resume.set_value();
    attempt.get();
    check(completed == std::future_status::ready, "reader startup waited for a delayed callback");
}

void delayed_reader_events(const fs::path& base, const fs::path& profiles) {
    using namespace std::chrono_literals;
    using Mode = LocalQuerySession::ReadMode;
    auto request = project(base, profiles, "delayed-reader", 73);
    ensure_private_directory(request.root / "node_modules", true);
    std::promise<void> entered, resume;
    const auto released = resume.get_future().share();
    std::atomic<bool> armed{false};
    // Subscribe first so the real event queue cannot deliver subsequent
    // edits to the reader until the test releases this callback.
    LocalChanges blocker({request.root}, [&](const auto&, bool) {
        if (armed.exchange(false)) { entered.set_value(); released.wait(); }
        return false;
    });
    std::shared_ptr<LocalQuerySession> reader;
    request.command = "status";
    request.query_session = &reader;
    const auto profile = shin::context::make_profile("generic-source", profiles);
    const auto classifications_read = [&] {
        return shin::context::ProjectFiles::scan(profile, request.root).classification_reads;
    };
    std::optional<std::size_t> before_close;
    request.maintenance_progress = [&](const std::string& stage) {
        if (stage == "final-verification") before_close = classifications_read();
    };
    check(local_project(request).at("ok") && reader && reader->can_retain_sources(), "automatic reader not ready");
    request.maintenance_progress = {};
    check(before_close == 0, "the reader took the preparing thread's classifications before its final check");
    check(classifications_read() > 0, "reader classifications remained on the preparing thread");
    request.query_session = nullptr;
    request.command = "query";
    request.query = "quotaLimit";
    request.diagnostic = true;
    const auto head = reader->description().at("snapshot_id").get<std::string>();
    blocker.flush();
    armed.store(true);
    struct Release {
        std::promise<void>& signal;
        bool done = false;
        void send() { if (!done) { done = true; signal.set_value(); } }
        ~Release() { send(); }
    } release{resume};
    write(request.root / "node_modules/ignored.js", "ignored");
    check(entered.get_future().wait_for(5s) == std::future_status::ready, "reader stream did not pause");
    const auto exercise = [&] {
        const auto query = reader->execute(request);
        check(query.at("snapshot_id") == head && query.at("source_context").get<std::string>().find("return 73;") != std::string::npos,
              "delayed drain lost a verified answer");
        for (const auto* phase : {"admission", "final"})
            check(query.at("notification_wait_ms").at(phase).at("inventory") > 0,
                  "reader borrowed an unfinished native confirmation");
        check(query.at("notification_fallback") == Json{{"admission", "wait-expired"}, {"final", "already-pending"}},
              "a delayed drain and a pending drain were indistinguishable");
        auto plain = request;
        plain.diagnostic = false;
        const auto answer = reader->execute(plain);
        check(!answer.contains("notification_fallback") && !answer.contains("notification_wait_ms") &&
              answer.at("source_context") == query.at("source_context"), "diagnostics changed the answer");
        auto read = request;
        read.command = "read"; read.query.clear(); read.path = "quota.cpp"; read.snapshot = head;
        const auto denied = [&](const LocalProjectRequest& call, std::string_view selection = {}) {
            try {
                const auto response = reader->execute(call, selection.empty() ? Mode::current : Mode::selected_only, selection);
                return response.is_null();
            } catch (const Error& error) { return error.code == "project-updating"; }
        };
        const auto following = reader->execute(read);
        check(following.at("notification_fallback") == Json{{"admission", "already-pending"}, {"final", "already-pending"}},
              "following read could not independently verify the tree");
        // A paired request can run on a newly created thread. Both
        // membership checks must still see the actual project.
        const auto peer = std::async(std::launch::async, [&] {
            Json elapsed = Json::object();
            const auto result = reader->execute(read, Mode::current, {}, {}, {}, &elapsed);
            const auto& waits = result.at("notification_wait_ms");
            check(elapsed.at("inventory") == waits.at("admission").at("inventory").get<double>() +
                  waits.at("final").at("inventory").get<double>() &&
                  elapsed.at("inventory").get<double>() > 0 && elapsed.at("notifications") >= elapsed.at("inventory"),
                  "fallback inventory duration was lost or charged twice");
            return result;
        }).get();
        check(peer.at("source_context") == following.at("source_context") &&
              peer.at("snapshot_id") == head, "a fresh worker changed the verified answer");
        write(request.root / "new.cpp", "int extra = 21;\n");
        check(denied(request) && reader->execute(read, Mode::notify_on_edit).is_null() &&
              std::async(std::launch::async, [&] { return denied(read); }).get(),
              "undelivered membership change left a current reader");
        shin::context::RuntimeOptions options;
        options.root = request.root; options.profile_dir = profiles;
        options.profile = shin::context::make_profile("generic-source", profiles);
        const auto selection = digest(shin::context::observe_worktree_metadata(options).payload);
        const auto selected = reader->execute(read, Mode::selected_only, selection);
        check(selected.at("query_scope") == "verified-unchanged-sources" &&
              selected.at("local_ready") == false && selected.at("snapshot_id") == head &&
              selected.at("notification_wait_ms").at("final").at("inventory") > 0,
              "partial reader changed scope or failed to verify both fences");
        check(denied(read, std::string(64, '0')), "foreign selection digest admitted a read");
        const auto stamp = fs::last_write_time(request.root / "new.cpp");
        write(request.root / "new.cpp", "int extra = 22;\n");
        fs::last_write_time(request.root / "new.cpp", stamp);
        check(denied(read, selection), "same-size edit with restored timestamp reused a selection");
        fs::remove(request.root / "new.cpp");

        // Prime a leaf while the original drain is still blocked. Even a
        // rename with no change in entry count must invalidate the selection.
        const auto leaf = request.root / "nested";
        ensure_private_directory(leaf, true);
        write(leaf / "new.cpp", "int extra = 21;\n");
        const auto nested = digest(shin::context::observe_worktree_metadata(options).payload);
        check(reader->execute(read, Mode::selected_only, nested).at("retrieval_ready") == true,
              "unchanged leaf failed independent verification");
        fs::rename(leaf / "new.cpp", leaf / "other.cpp");
        check(denied(read, nested), "equal-count rename reused a pending reader's selection");
        fs::remove(leaf / "other.cpp");
        fs::remove(leaf);
        for (const auto* rule : {".gitignore", ".shinignore"}) {
            write(request.root / rule, "quota.cpp\n");
            check(denied(read), "changed exclusions disclosed an earlier selection");
            fs::remove(request.root / rule);
        }
        const auto file = request.root / "quota.cpp";
        const auto before = fs::last_write_time(file);
        write(file, "int quotaLimit() { return 44; }\n");
        fs::last_write_time(file, before);
        check(denied(request), "modified source passed the independent admission fence");

        // The requested bytes are unchanged. The sibling edit still
        // invalidates the full snapshot until a new selection is supplied.
        read.path = "README.md";
        check(denied(read), "unchanged bytes hid an edit outside the requested file");
        const auto updated = digest(shin::context::observe_worktree_metadata(options).payload);
        check(reader->execute(read, Mode::selected_only, updated).at("retrieval_ready") == true,
              "unchanged document could not be read from the current selection");
        // Even a matching observation of the live sources cannot authorize
        // a replaced publication.
        const auto manifest = request.home / "projects" / digest(request.root.string()) /
            "index/docs/kb/generated/manifest.json";
        fs::last_write_time(manifest, fs::last_write_time(manifest) - 2s);
        check(denied(read, updated), "matching input metadata admitted a changed publication");
    };
    auto result = std::async(std::launch::async, exercise);
    const auto completed = result.wait_for(5s);
    release.send();
    result.get();
    check(completed == std::future_status::ready, "a read waited for the blocked event callback");
    check(!reader->observed_unchanged(), "delayed events restored the original reader epoch");
}

void delayed_cold_observation(const fs::path& base, const fs::path& profiles) {
    using namespace std::chrono_literals;
    const auto request = project(base, profiles, "delayed-cold", 11);
    const auto workspace = request.home / "projects" / digest(request.root.string());
    const auto original = parse_json(read_text(workspace / "state.json", 65536, true)).at("prepared_snapshot");
    const auto source = request.root / "quota.cpp";
    const auto stamp = fs::last_write_time(source);
    const std::vector<fs::path> roots{request.root, workspace / "index", workspace};
    std::promise<void> project_entered, session_entered, resume;
    const auto released = resume.get_future().share();
    std::atomic<bool> arm_project{false}, arm_session{false};
    LocalChanges project_queue({request.root}, [&](const auto&, bool) {
        if (arm_project.exchange(false)) { project_entered.set_value(); released.wait_for(5s); }
        return false;
    });
    LocalChanges session_queue(local_refresh_monitor_roots(roots, true), [&](const auto&, bool) {
        if (arm_session.exchange(false)) { session_entered.set_value(); released.wait_for(5s); }
        return false;
    }, {}, local_refresh_monitor_roots(roots));
    project_queue.flush();
    session_queue.flush();
    arm_project = true;
    arm_session = true;
    write(source, "int quotaLimit() { return 12; }\n");
    fs::last_write_time(source, stamp);
    check(project_entered.get_future().wait_for(5s) == std::future_status::ready &&
          session_entered.get_future().wait_for(5s) == std::future_status::ready,
          "cold observation did not stall both native queues");
    LocalRefreshWorker worker;
    auto tick = std::async(std::launch::async, [&] {
        return worker.execute(payload(request), [] { return false; });
    });
    const auto completed = tick.wait_for(2s);
    resume.set_value();
    const auto result = tick.get();
    check(completed == std::future_status::ready, "fresh inventory waited for an optional observation");
    check(!hit(result) && result.at("phase") == "coalescing" &&
          result.at("observation").at("status") == "stale" &&
          result.at("refresh_work").at("idle_checkpoint_miss") == "observation-deferred",
          "delayed opening hid a same-size edit or supplied checkpoint authority");
    // Releasing the callbacks is not a delivery fence. Complete the actual
    // edit using the worktree from the stalled turn, as the controller does.
    // Publication invalidates the old checkpoint and cannot be an idle hit.
    project_queue.flush();
    session_queue.flush();
    const auto published = worker.execute(payload(request, result.at("observation").at("worktree_id")),
                                          [] { return false; });
    check(published.value("ok", false) && published.value("phase", "") == "current" &&
          published.value("rebuilt", false) && !hit(published) && published.at("snapshot_id") != original,
          "cold observation did not publish the same-size edit");
    session_queue.flush();
    // Count only unchanged turns. A deferred opening needs a fresh full
    // check and a late workspace event can veto that check's checkpoint.
    std::string misses;
    for (int turn = 0; turn < 4; ++turn) {
        const auto idle = worker.execute(payload(request), [] { return false; });
        check(idle.value("ok", false) && idle.value("phase", "") == "current" && !idle.at("rebuilt").get<bool>() &&
              idle.at("observation").at("snapshot_current") == true &&
              idle.at("observation").at("snapshot_id") == published.at("snapshot_id"),
              "cold recovery changed the newly published snapshot");
        const auto& work = idle.at("refresh_work");
        if (hit(idle)) {
            check(turn > 0 && work.at("source_content_reverified") == false &&
                  work.at("generated_content_reverified") == false,
                  "cold recovery skipped the full check or misreported reuse");
            return;
        }
        misses += " " + work.value("idle_checkpoint_miss", "unknown");
    }
    throw std::runtime_error("cold observation did not recover after native delivery:" + misses);
}

void delayed_retry_events(const fs::path& base, const fs::path& profiles) {
    using namespace std::chrono_literals;
    const auto request = project(base, profiles, "delayed-retry", 13);
    ensure_private_directory(request.root / "node_modules", true);
    const auto workspace = request.home / "projects" / digest(request.root.string());
    const std::vector<fs::path> roots{request.root, workspace / "index", workspace};
    std::promise<void> entered, release, observation;
    const auto resume = release.get_future().share();
    std::atomic<bool> armed{false};
    LocalChanges blocker(local_refresh_monitor_roots(roots, true), [&](const auto&, bool) {
        if (armed.exchange(false)) { entered.set_value(); resume.wait_for(5s); }
        return false;
    }, {}, local_refresh_monitor_roots(roots));
    LocalRefreshWorker worker;
    const auto original = warm(worker, request).at("observation").at("snapshot_id");
    blocker.flush();
    armed.store(true);
    write(request.root / "node_modules/probe.ts", "hold delivery");
    check(entered.get_future().wait_for(5s) == std::future_status::ready, "retry stream did not pause");
    auto frame = payload(request);
    frame["requalify"] = true;
    frame["diagnostics"] = true;
    auto retry = std::async(std::launch::async, [&] {
        return worker.execute(frame, [] { return false; }, [&](const Json& progress) {
            if (progress.at("stage") == "observation") observation.set_value();
        });
    });
    const auto pending = observation.get_future().wait_for(150ms);
    release.set_value();
    const auto result = retry.get();
    check(result.at("ok") && !hit(result) && result.at("observation").at("snapshot_id") == original,
          "a retry reused an old checkpoint or changed unchanged evidence");
    const auto next = current(worker, request);
    if (!hit(next)) throw std::runtime_error("retry lost its checkpoint after " +
        result.at("refresh_work").value("idle_checkpoint_miss", "unknown"));
    check(pending == std::future_status::timeout, "retry raced its opening delivery");
}

enum class DeliveryCase { idle, change, pending };
void delayed_idle_events(const fs::path& base, const fs::path& profiles, DeliveryCase scenario) {
    using namespace std::chrono_literals;
    const auto request = project(base, profiles, scenario == DeliveryCase::idle ? "delayed-idle" :
                                 scenario == DeliveryCase::change ? "delayed-change" : "pending-change", 11);
    ensure_private_directory(request.root / "node_modules", true);
    const auto workspace = request.home / "projects" / digest(request.root.string());
    const std::vector<fs::path> roots{request.root, workspace / "index", workspace};
    std::promise<void> entered, release;
    const auto resume = release.get_future().share();
    std::atomic<bool> armed{false};
    // Subscribe before the worker so a subsequent source event cannot reach
    // it until this callback returns. Only the triggering file is excluded.
    LocalChanges blocker(local_refresh_monitor_roots(roots, true), [&](const auto&, bool) {
        if (armed.exchange(false)) { entered.set_value(); resume.wait_for(5s); }
        return false;
    }, {}, local_refresh_monitor_roots(roots));
    LocalRefreshWorker worker;
    const auto original = warm(worker, request).at("observation").at("snapshot_id");
    blocker.flush();
    armed.store(true);
    write(request.root / "node_modules/probe.ts", "hold delivery");
    check(entered.get_future().wait_for(5s) == std::future_status::ready, "idle stream did not pause");
    auto frame = payload(request);
    frame["diagnostics"] = true;
    const auto source = request.root / "quota.cpp";
    const auto replace = [&] {
        const auto stamp = fs::last_write_time(source);
        write(source, "int quotaLimit() { return 12; }\n");
        fs::last_write_time(source, stamp);
    };
    if (scenario != DeliveryCase::idle) {
        // Only the coordinator has seen the change. The worker subscriber
        // remains behind the paused callback until this test releases it.
        if (scenario == DeliveryCase::pending)
            check(!blocker.flush_for_query(), "delayed peer drain finished unexpectedly");
        replace();
        frame["change_pending"] = true;
        auto changed = std::async(std::launch::async, [&] {
            return worker.execute(frame, [] { return false; });
        });
        const auto completed = changed.wait_for(2s);
        release.set_value();
        const auto result = changed.get();
        check(completed == std::future_status::ready && !hit(result) &&
              result.value("phase", "") == "coalescing" && result.at("observation").at("status") == "stale" &&
              result.at("observation").at("changes").at("source_facts_changed") == 1 &&
              result.contains("selection_edits") && !result.contains("live_qualification"),
              "change waited for delayed delivery or reused an invalidated checkpoint");
        const auto& work = result.at("refresh_work");
        const auto& detail = work.at("metadata_open_detail");
        check(work.at("idle_checkpoint_miss") == "observation-deferred" &&
              detail.at("state") == (scenario == DeliveryCase::change ? "timed-out" : "pending") &&
              !detail.contains("native_ms") && !work.contains("metadata_verify_ms") &&
              !work.contains("metadata_close_ms") && !work.contains("metadata_reconciliation_ms"),
              "unfinished change delivery reported a checkpoint verification");
        check(warm(worker, request).at("observation").at("snapshot_id") != original,
              "late delivery admitted the original generation after a change");
        return;
    }
    std::promise<void> started;
    auto tick = std::async(std::launch::async, [&] {
        return worker.execute(frame, [] { return false; }, [&](const Json& progress) {
            if (progress.at("stage") == "admission") started.set_value();
        });
    });
    const bool admitted = started.get_future().wait_for(2s) == std::future_status::ready;
    const auto pending = tick.wait_for(100ms);
    replace();
    release.set_value();
    const auto result = tick.get();
    check(admitted && pending == std::future_status::timeout, "idle check bypassed mandatory event delivery");
    check(!hit(result) && result.value("ok", false) && result.value("phase", "") != "current",
          "late source event certified the old checkpoint");
    const auto& work = result.at("refresh_work");
    check(work.at("metadata_open_ms").get<double>() > 0 && !work.contains("metadata_reconciliation_ms") &&
          (!work.contains("metadata_close_ms") || work.contains("metadata_verify_ms")),
          "a delayed event lost its completed wait or reported a checkpoint hit");
    check(warm(worker, request).at("observation").at("snapshot_id") != original,
          "fresh qualification did not recover after delayed delivery");
}
void delayed_candidate_events(const fs::path& base, const fs::path& profiles) {
    using namespace std::chrono_literals;
    const auto request = project(base, profiles, "delayed-events", 11);
    ensure_private_directory(request.root / "node_modules", true);
    const auto workspace = request.home / "projects" / digest(request.root.string());
    const auto head = workspace / "index/docs/kb/generated/manifest.json";
    const auto receipt = workspace / "qualification/state.json";
    LocalRefreshWorker worker;
    struct Delay { const char* start; const char* edit; bool both = false; };
    int version = 11;
    bool reused = false;
    const auto exercise = [&](const Delay& delay) {
        const auto original = read_text(head, 1024 * 1024, false);
        const auto prior = read_text(receipt, 256 * 1024, true);
        const auto revision = std::to_string(++version);
        write(request.root / "quota.cpp", "int quotaLimit() { return " + revision + "; }\n");
        std::promise<void> entered, peer_entered, resume;
        auto released = resume.get_future().share();
        std::atomic<bool> armed{false}, peer_armed{false};
        // Hold the project stream on an excluded file. Test the workspace
        // stream both as an independent witness and with delivery stalled.
        LocalChanges blocker({request.root}, [&](const auto&, bool) {
            if (armed.exchange(false)) { entered.set_value(); released.wait(); }
            return false;
        });
        // This test stalls delivery on an existing stream. Pin both native
        // streams before the first observation so optional startup cannot
        // race the deliberate stall. In the single-stream case the workspace
        // subscription stays unblocked as an independent witness.
        const std::vector<fs::path> roots{request.root, workspace / "index", workspace};
        LocalChanges peer(local_refresh_monitor_roots(roots, true), [&](const auto&, bool) {
            if (peer_armed.exchange(false)) { peer_entered.set_value(); released.wait_for(5s); }
            return false;
        }, std::function<void()>{}, local_refresh_monitor_roots(roots));
        struct Release {
            std::promise<void>& signal;
            bool done = false;
            void send() { if (!done) { done = true; signal.set_value(); } }
            ~Release() { send(); }
        } release{resume};
        blocker.flush();
        peer.flush();
        check(blocker.healthy() && peer.healthy(), "delayed events require both native streams");
        const auto stale = worker.execute(payload(request), [] { return false; });
        check(stale.value("phase", "") == "coalescing", "edit was not observed before delaying delivery");
        // The first observation also touched the workspace. Finish setup
        // delivery on both queues before arming a specific stream.
        blocker.flush();
        peer.flush();
        auto frame = payload(request, stale.at("observation").at("worktree_id"));
        frame["diagnostics"] = true;
        bool held = false, edited = false, ready_to_hold = true;
        std::optional<std::uint64_t> runs_before_check;
        const auto result = worker.execute(frame, [] { return false; }, [&](const Json& progress) {
            if (!held && progress.at("stage") == delay.start) {
                // An earlier inventory probe can still own the shared drain.
                // In the timeout cases, first establish a free slot, or all
                // validation calls could see only "pending". Do not drain
                // before the cases that intentionally inject a late edit.
                const auto deadline = std::chrono::steady_clock::now() + 5s;
                if (!delay.edit) {
                    while (!blocker.begin_observation()) {
                        if (!blocker.healthy() || std::chrono::steady_clock::now() >= deadline) {
                            ready_to_hold = false;
                            return;
                        }
                        std::this_thread::sleep_for(1ms);
                    }
                }
                armed.store(true);
                peer_armed.store(delay.both);
                write(request.root / "node_modules/probe.ts", revision);
                held = entered.get_future().wait_until(deadline) == std::future_status::ready;
                if (delay.both) held = held && peer_entered.get_future().wait_for(5s) == std::future_status::ready;
            }
            if (delay.edit && held && progress.at("stage") == delay.edit) {
                if (progress.at("stage") == "validation-check")
                    runs_before_check = shin::context::generation_execution_count();
                write(request.root / ("arrived" + revision + ".ts"), "export const arrived = true;\n");
                edited = true;
            }
            if (progress.at("stage") == "publication") release.send();
        });
        release.send();
        check(ready_to_hold, "project stream was already draining before the controlled delay");
        check(held, "project event stream never paused");
        if (delay.edit) {
            check(edited && result.value("phase", "") != "current" && !result.contains("live_qualification") &&
                  original == read_text(head, 1024 * 1024, false) &&
                  prior == read_text(receipt, 256 * 1024, true), "delayed delivery admitted a changed candidate");
            if (runs_before_check)
                check(result.at("error").at("code") == "file-changed-during-verification" &&
                      shin::context::generation_execution_count() == *runs_before_check,
                      "an unavailable watch allowed regeneration after a new file arrived");
            check(current(worker, request).at("phase") == "current", "delayed observation prevented recovery");
        } else {
            if (!result.contains("refresh_work")) throw std::runtime_error(result.dump());
            const auto& work = result.at("refresh_work");
            if (std::string_view(delay.start) == "candidate-build")
                check(work.at("candidate_saved_reads") == 0, "a stalled drain supplied a staged read");
            // Opening a bounded observation can decline even on a pinned
            // stream. Verify the stronger fallback, then arrange the same
            // case again. Fallback alone must never pass the delay test.
            if (work.value("validation_watch_unavailable", 0u) > 0) {
                check(result.at("phase") == "current" && work.at("validation_full_passes") >= 3 &&
                      work.at("validation_metadata_only_files") == 0 && !work.contains("validation_peer_checks") &&
                      !work.contains("source_peer_checks") && work.at("source_membership_walks") >= 1,
                      "missing stream did not restore independent byte checks");
                return false;
            }
            if (result.at("phase") != "current" || work.value("validation_drain_timeouts", 0u) == 0 ||
                work.value("validation_drain_pending", 0u) == 0 || work.at("validation_full_passes") < 1)
                throw std::runtime_error(std::string("incomplete delayed validation at ") + delay.start +
                                         (delay.both ? " (both streams) " : " ") + work.dump());
            const bool validated = work.value("validation_peer_checks", 0u) != 0;
            const bool cached = work.value("source_peer_checks", 0u) != 0;
            if (delay.both) {
                check(!work.contains("validation_peer_checks") && !work.contains("source_peer_checks") &&
                      work.at("validation_full_passes") > 1 && work.at("source_membership_walks") >= 1,
                      "two delayed streams did not fall back to independent source walks");
            } else if (!validated || !cached) {
                // An unblocked peer may itself time out, or observe queued
                // events. Require proof of the fallback in each affected
                // phase, then re-establish this SAME case within its cap.
                // It still has to complete with both positive confirmations.
                const auto miss = work.value("idle_checkpoint_miss", "");
                const bool deferred = miss == "observation-deferred" || miss == "observation-unavailable";
                if (!validated && (work.at("validation_full_passes") < 3 ||
                        work.at("validation_metadata_only_files") != 0 ||
                        !(deferred || work.contains("validation_peer_busy") || work.contains("validation_peer_changed"))))
                    throw std::runtime_error(std::string("unexplained validation fallback at ") + delay.start + " " + work.dump());
                // If every validation pass read all bytes, finish_refresh
                // transfers no audit. The cache then has no peer to consult
                // and must walk membership on both sides of its read.
                const bool full_cache = !validated && work.at("source_membership_walks") >= 2;
                if (!cached && !full_cache && (work.at("source_membership_walks") < 1 ||
                        !(deferred || work.contains("source_peer_busy") || work.contains("source_peer_changed"))))
                    throw std::runtime_error(std::string("unexplained cache fallback at ") + delay.start + " " + work.dump());
                return false;
            }
            reused |= work.value("validation_watch_reused", false);
        }
        return true;
    };
    // Stall before the optional subscription opens. The check must detect
    // the new member even when no watch could establish an opening epoch.
    for (const auto delay : {Delay{"observation", "validation-check"},
                             Delay{"candidate-build", nullptr}, Delay{"candidate-build", "validation-doctor"},
                             Delay{"candidate-inputs", nullptr}, Delay{"validation-profile-check", nullptr},
                             Delay{"candidate-inputs", "source-cache"}, Delay{"validation-profile-check", "validation-doctor"},
                             Delay{"candidate-inputs", nullptr, true}, Delay{"candidate-inputs", "source-cache", true}}) {
        for (unsigned attempt = 1; !exercise(delay); ++attempt)
            if (attempt == 3)
                throw std::runtime_error(std::string("could not establish delayed validation at ") + delay.start);
    }
    check(reused, "staging never retained a healthy observation stream");
}
#endif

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

void recover_manifest_drift(const fs::path& base, const fs::path& profiles) {
    const auto request = project(base, profiles, "manifest-drift", 43);
    const auto receipt = request.home / "projects" / digest(request.root.string()) / "qualification/state.json";
    // A newly excluded build folder changes the generated counters, not
    // worktree membership. Only a missing receipt should force staging.
    const auto build = request.root / "build";
    ensure_private_directory(build, true);
    write(build / "noise.ts", "export const ignored = 1;\n");
    LocalRefreshWorker repair_worker;
    const auto unchanged = current(repair_worker, request);
    check(!unchanged.at("rebuilt").get<bool>(), "ignored directory triggered a needless publication");
    const auto prior_snapshot = unchanged.at("observation").at("snapshot_id");
    fs::remove(receipt);
    const auto retry = repair_worker.execute(payload(request), [] { return false; });
    if (retry.value("phase", "") != "coalescing" || retry.contains("live_qualification") || fs::exists(receipt))
        throw std::runtime_error("manifest drift bypassed the first observation: " + retry.dump());
    auto repair_frame = payload(request, retry.at("observation").at("worktree_id"));
    repair_frame["diagnostics"] = true;
    const auto repaired = repair_worker.execute(repair_frame, [] { return false; });
    if (repaired.value("phase", "") != "current" || !repaired.value("rebuilt", false) ||
        repaired.at("snapshot_id") == prior_snapshot || repaired.at("refresh_work").at("live_checks_reused") != false ||
        repaired.at("live_qualification").get<std::string>().size() != 64)
        throw std::runtime_error("manifest was not independently rebuilt and qualified: " + repaired.dump());
    check(hit(warm(repair_worker, request)), "repaired manifest did not settle");
}

void derived_output_rebuild_boundaries() {
    const auto& dir = shin::context::kGeneratedDir;
    const Json paths = Json::array({(dir / "links.jsonl").generic_string(), (dir / "manifest.json").generic_string()});
    const Json drift{{"missing_files", Json::array()}, {"stale_files", paths}};
    const Json summary{{"missing_files", 0}, {"orphan_files", 0}, {"stale_files", 2}};
    const Json sample{
        {"quality_reuse", {{"cache_status", "miss"}, {"reused", false}}},
        {"freshness", {{"mode", "full-generated-output"}, {"current", false}, {"missing_files", 0}, {"stale_files", 2}}},
        {"gates", Json::array({
            {{"id", "profile-check"}, {"attempted", true}, {"status", "passed"}},
            {{"id", "doctor"}, {"attempted", true}, {"status", "passed"}},
            {{"id", "check"}, {"attempted", true}, {"status", "failed"}, {"result", {{"ok", false}, {"drift", drift}}}},
            {{"id", "vacuum"}, {"attempted", true}, {"status", "failed"},
             {"result", {{"ok", false}, {"apply", false}, {"summary", summary}}}}
        })}};
    check(needs_derived_output_rebuild(sample), "verified link drift did not request a new candidate");
    const auto reject = [&](const char* field, Json value) {
        auto changed = sample;
        changed[Json::json_pointer(field)] = std::move(value);
        if (needs_derived_output_rebuild(changed))
            throw std::runtime_error(std::string("unsafe rebuild after change to ") + field);
    };
    reject("/quality_reuse/cache_status", "hit");
    reject("/freshness/stale_files", 1);
    reject("/freshness/missing_files", 1);
    reject("/gates/0/status", "failed");
    reject("/gates/1/status", "failed");
    reject("/gates/2/result/drift/stale_files/0", (dir / "facts.jsonl").generic_string());
    reject("/gates/2/result/drift/missing_files", paths);
    reject("/gates/3/attempted", false);
    reject("/gates/3/result/summary/orphan_files", 1);
    reject("/gates/3/result/summary/stale_files", 1);
    reject("/gates/3/result/apply", true);
    reject("/error", Json{{"code", "source-io-error"}});
}

void recover_local_link_drift(const fs::path& base, const fs::path& profiles) {
    const auto request = project(base, profiles, "linked-asset", 51);
    const auto docs = request.root / "docs";
    ensure_private_directory(docs, true);
    write(request.root / "README.md", "# Quota\n\n![Plot](docs/plot.png)\n");
    LocalRefreshWorker worker;
    auto previous = warm(worker, request);
    const auto workspace = request.home / "projects" / digest(request.root.string());
    const auto manifest = workspace / "index/docs/kb/generated/manifest.json";
    const auto receipt = workspace / "qualification/state.json";
    const auto warnings = [&] { return parse_json(read_text(manifest, 1024 * 1024, false)).at("broken_local_link_count"); };
    check(warnings() == 1, "missing image did not start with one link warning");
    const auto change = [&](bool present) {
        const auto before = previous.at("observation").at("snapshot_id");
        const auto identity = previous.at("observation").at("worktree_id");
        const auto saved = read_text(receipt, 1024 * 1024, false);
        if (present) write(docs / "plot.png", "asset");
        else fs::remove(docs / "plot.png");
        const auto first = worker.execute(payload(request), [] { return false; });
        check(first.value("phase", "") == "coalescing" && !first.contains("live_qualification") &&
              first.at("observation").at("worktree_id") == identity &&
              read_text(receipt, 1024 * 1024, false) == saved,
              "a link-only change blocked the project or skipped confirmation");
        auto frame = payload(request, identity);
        frame["diagnostics"] = true;
        const auto updated = worker.execute(frame, [] { return false; });
        check(updated.value("phase", "") == "current" && updated.value("rebuilt", false) &&
              updated.at("snapshot_id") != before && updated.at("refresh_work").at("live_checks_reused") == false &&
              updated.at("refresh_work").at("validation_full_passes") >= 1 &&
              updated.at("refresh_work").at("source_files") == 2 &&
              updated.at("refresh_work").at("validation_verified_source_files") ==
                  2 * updated.at("refresh_work").at("validation_full_passes").get<unsigned>() &&
              warnings() == (present ? 0 : 1), "link-only rebuild did not requalify both text sources");
        previous = warm(worker, request);
        check(previous.at("observation").at("snapshot_id") == updated.at("snapshot_id"),
              "link repair failed to settle on its verified generation");
    };
    change(true);
    write(docs / "unrelated.png", "asset");
    check(!current(worker, request).value("rebuilt", true), "unreferenced image forced a publication");
    change(false);
    fs::remove(receipt);
    // Exercise the same change without a receipt.
    fs::remove(docs / "unrelated.png");
    write(docs / "plot.png", "asset");
    const auto recovered = current(worker, request);
    check(recovered.value("rebuilt", false) && warnings() == 0, "lost receipt stalled link recovery");
}

#ifdef __APPLE__
void wide_publication_handoff(const fs::path& base, const fs::path& profiles) {
    const auto request = project(base, profiles, "wide-handoff", 42);
    for (int i = 0; i < 510; ++i)
        write(request.root / ("note-" + std::to_string(i) + ".txt"), "independent source\n");
    LocalRefreshWorker worker;
    const auto stale = worker.execute(payload(request), [] { return false; });
    auto refresh = payload(request, stale.at("observation").at("worktree_id"));
    refresh["diagnostics"] = true;
    const auto result = worker.execute(refresh, [] { return false; });
    const auto& work = result.at("refresh_work");
    check(work.at("source_files") == 512 && work.at("source_transfer_walks") == 4 &&
          work.at("source_transfer_mixed_read_ms") > 0 &&
          work.at("source_transfer_mixed_read_ms") <= work.at("source_transfer_verify_ms") &&
          work.at("validation_verified_source_files").get<unsigned>() ==
              512 * work.at("validation_full_passes").get<unsigned>() && work.at("validation_full_passes") > 0,
          "large handoff skipped a transfer walk or source byte check");
    const Json published{{"kind", "published"}, {"snapshot", result.at("snapshot_id")},
                         {"live_qualification", result.at("live_qualification")}};
    auto reader = payload(request);
    reader.erase("worktree");
    reader["schema_version"] = "shin.local-resident.v1";
    reader["retain_on_change"] = true;
    reader["preload"] = true;
    const auto normal = shin::context::worker_count_for_items(8);
    const auto accepted = LocalResidentWorker(reader, [&](auto) { return published; }).ready().at("preparation");
    check(accepted.at("reader_preparation").at("phase_ms").contains("preload-sources") &&
          accepted.at("snapshot_id") == published.at("snapshot") &&
          accepted.at("reader_preparation").at("phase_ms").contains("final-verification") &&
          shin::context::worker_count_for_items(8) == normal, "wide preload leaked its source limit or lost a fence");
    const auto path = request.root / "note-509.txt";
    const auto stamp = fs::last_write_time(path);
    bool replaced = false, refused = false;
    try {
        LocalResidentWorker raced(reader, [&](auto) {
            fs::rename(path, base / "old-note");
            write(path, "independent source\n");
            fs::last_write_time(path, stamp);
            replaced = true;
            return published;
        });
    } catch (const Error&) { refused = true; }
    catch (const shin::context::CliError&) { refused = true; }
    check(replaced && refused && shin::context::worker_count_for_items(8) == normal,
          "wide preload accepted a replaced source or leaked its worker limit");
}
#endif

void closing_profile_handoff(const fs::path& base, const fs::path& profiles) {
    const auto request = project(base, profiles, "closing-profile", 36);
    const auto workspace = request.home / "projects" / digest(request.root.string());
    const auto config = load_config(workspace / "config/state.json");
    const auto revision = shin::context::make_profile(config.profile, config.profile_dir).config_hash;
    const auto identity = directory_identity(config.root);
    const auto source = config.root / "quota.cpp";
    write(source, "int quotaLimit() { return 45; }\n");
    CurrentObservation observed;
    observed.stale_profile_hash = revision;
    const auto stale = sample_for_qualification(config, identity, observed);
    check(stale.at("status") == "stale" && observed.stale_profile_valid == true &&
          observed.sources && !observed.selection_edits.empty() && !observed.lock &&
          !stale.contains("stale_profile_valid") && !stale.contains("selection_edits"),
          "closing policy result was lost or exposed");
    observed.stale_profile_hash = "another-revision";
    check(sample_for_qualification(config, identity, observed).at("status") == "stale" &&
          !observed.stale_profile_valid.has_value(), "different profile reused the closing check");
    observed.stale_profile_hash = revision;
    const auto interrupted = sample_for_qualification(config, identity, observed, [&](const std::string& stage) {
        if (stage == "observation-stability") fs::remove(source);
    });
    check(interrupted.at("status") == "error" && !observed.sources && !observed.stale_profile_valid.has_value() &&
          observed.selection_edits.empty() && !observed.snapshot && !observed.lock,
          "failed closing walk supplied stale inventory, edits or policy");
    fs::remove(config.root / "README.md");
    check(sample_for_qualification(config, identity, observed).at("status") == "stale" &&
          observed.stale_profile_valid == false, "empty project passed strict policy");
    LocalRefreshWorker worker;
    const auto denied = worker.execute(payload(request), [] { return false; });
    check(!denied.value("ok", true) && denied.at("error").at("code") == "invalid-policy" &&
          !denied.contains("selection_inventory"), "invalid project supplied a partial read");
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
#ifdef __APPLE__
    // Include the excluded directory in the newly published inventory.
    ensure_private_directory(request.root / "node_modules", true);
#endif
    write(source, "int quotaLimit() { return 91; }\n");
    fs::last_write_time(source, stamp);
    const auto stale = fresh(request, replacement.at("live_qualification"));
    check(stale.at("phase") == "coalescing" && !stale.contains("live_qualification"),
          "a stale generation issued a live handoff");
#ifdef __APPLE__
    shin::context::RuntimeOptions observed;
    observed.root = request.root; observed.profile_dir = profiles;
    observed.profile = shin::context::make_profile("generic-source", profiles);
    check(!first.contains("selection_inventory") && !replacement.contains("selection_inventory") &&
          stale.at("selection_inventory") == digest(shin::context::observe_worktree_metadata(observed).payload),
          "partial-read baseline is not bound to the observed changed tree");
#endif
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
    auto preload = reader;
    preload.erase("live_qualification");
    preload["retain_on_change"] = true;
    preload["preload"] = true;
    const Json published{{"kind", "published"}, {"snapshot", rebuilt.at("snapshot_id")},
                         {"live_qualification", committed}};
    const auto handoff = [&](const std::function<Json()>& confirmed) {
        std::optional<std::chrono::steady_clock::time_point> first_deadline;
        return LocalResidentWorker(preload, [&](auto deadline) {
            if (first_deadline) check(deadline == *first_deadline, "cache work reset the publication deadline");
            else first_deadline = deadline;
            return confirmed();
        }).ready().at("preparation");
    };
    const auto denied = [&](const std::function<Json()>& confirmed) {
        try { (void)handoff(confirmed); }
        catch (const Error&) { return true; }
        catch (const shin::context::CliError&) { return true; }
        return false;
    };
    const auto accepted = handoff([&] { return published; });
    const auto& phases = accepted.at("reader_preparation").at("phase_ms");
    check(accepted.at("publication_preloaded") == true && accepted.at("live_checks_reused") == true &&
          accepted.at("snapshot_id") == rebuilt.at("snapshot_id") &&
          phases.contains("preload-generation") && phases.contains("preload-graph") &&
          phases.contains("publication-wait") && phases.contains("final-verification"),
          "verified preload was not consumed by its reader");
    const Json warm{{"kind", "warm-cache"}};
    const auto warmed = handoff([&, step = 0]() mutable { return step++ ? published : warm; });
    check(warmed.value("source_cache_preloaded", false) && warmed.value("live_checks_reused", false) &&
          warmed.at("snapshot_id") == published.at("snapshot") &&
          warmed.at("reader_preparation").at("phase_ms").contains("preload-cache") &&
          warmed.at("reader_preparation").at("phase_ms").contains("final-verification") &&
          !warmed.contains("source_image_seal"), "checked cache was not consumed under the committed receipt");
    check(denied([&] { return warm; }), "reader accepted a second cache request");
    check(denied([&] { auto frame = warm; frame["extra"] = true; return frame; }),
          "reader accepted an extended cache request");
    check(denied([&, step = 0]() mutable {
        if (!step++) return warm;
        auto reply = published; reply["live_qualification"] = identity; return reply;
    }), "warm cache replaced publication authority");
    const auto directory = request.home / "projects" / digest(request.root.string()) / "observer/source-cache";
    fs::path image;
    for (const auto& item : fs::directory_iterator(directory))
        if (item.path().extension() == ".sqlite") image = item.path();
    check(!image.empty(), "no published search cache");
    const auto original = shin::context::read_file(image);
    check(denied([&, step = 0]() mutable {
        if (!step++) return warm;
        auto bytes = original;
        bytes.back() ^= 1;
        write(image, bytes);
        return published;
    }), "reader used a cached copy after replacement of the published image");
    write(image, original);
    check(denied([&, step = 0]() mutable {
        if (!step++) return warm;
        write(request.root / "during-warm.ts", "export const fresh = 1;\n");
        return published;
    }), "reader used a warmed cache after a source addition");
    fs::remove(request.root / "during-warm.ts");
    check(handoff([&] { return published; }).at("live_checks_reused") == true,
          "an interrupted cache preload changed the committed publication");
    check(denied([&] { auto reply = published; reply["snapshot"] = "fnv1a64:0000000000000000"; return reply; }),
          "reader accepted a different published head");
    check(denied([&] { auto reply = published; reply["live_qualification"] = identity; return reply; }),
          "reader accepted an earlier publication decision");
    check(denied([&] { auto reply = published; reply["extra"] = 1; return reply; }),
          "reader accepted an extended publication command");
    check(denied([&] {
        write(request.root / "late.ts", "export const late = 1;\n");
        return published;
    }), "a file added during the publisher wait entered a ready reader");
    fs::remove(request.root / "late.ts");
    check(denied([&] {
        write(request.root / ".shinignore", "quota.cpp\n");
        return published;
    }), "a changed exclusion entered a preloaded reader");
    fs::remove(request.root / ".shinignore");
    const auto receipt = request.home / "projects" / digest(request.root.string()) / "qualification/state.json";
    const auto saved = read_text(receipt, 256 * 1024, true);
    auto state = parse_json(saved);
    state["qualified_at_ms"] = state.at("qualified_at_ms").get<std::int64_t>() + 1;
    {
        // A second publisher can qualify identical bytes while a reader is
        // finishing. A session must never escape on a superseded receipt.
        auto attempt = request;
        attempt.command = "status";
        std::shared_ptr<LocalQuerySession> session;
        LocalLiveQualification live;
        attempt.query_session = &session;
        attempt.live_qualification = &live;
        bool generation = false, graph = false, confirmed = false, replaced = false;
        live.await_publication = [&](const LocalLiveQualification::WarmCache&) {
            check(generation && graph && !session, "reader preparation crossed the publication boundary");
            confirmed = true;
            return std::pair{published.at("snapshot").get<std::string>(), committed};
        };
        attempt.maintenance_progress = [&](const std::string& stage) {
            if (stage == "preload-generation") generation = !confirmed;
            if (stage == "preload-graph") graph = !confirmed;
            if (stage == "final-verification" && confirmed && !replaced) {
                write(receipt, state.dump());
                replaced = true;
            }
        };
        bool rejected = false;
        try { (void)local_project(attempt); }
        catch (const Error& error) { rejected = error.code == "project-updating"; }
        check(replaced && live.reused && rejected && !session, "reader served after a late receipt change");
        write(receipt, saved);
        check(handoff([&] { return published; }).at("live_checks_reused") == true,
              "a failed handoff contaminated the next reader");
    }
    write(receipt, state.dump());
    check(denied([&] { return published; }), "a replacement receipt admitted an old preload");
    check(!reused(committed), "a replaced receipt reused a superseded doctor decision");
    fs::remove(receipt);
    const auto recovered = fresh(request, committed);
    check(!recovered.at("refresh_work").at("live_checks_reused").get<bool>() && !hit(recovered),
          "missing receipt allowed a previous verdict");
    const auto recovered_identity = recovered.at("live_qualification").get<std::string>();
    check(recovered_identity != committed && reused(recovered_identity) && !reused(committed),
          "reader did not bind the new full qualification exactly");
#ifdef __APPLE__
    // A missing receipt requires full qualification even when the optional
    // project stream cannot open an inventory. Hold its queue until the
    // replacement worker has returned, without changing any eligible input.
    {
        using namespace std::chrono_literals;
        std::promise<void> entered, release;
        const auto resume = release.get_future().share();
        std::atomic<bool> armed{false};
        LocalChanges blocker({request.root}, [&](const auto&, bool) {
            if (armed.exchange(false)) { entered.set_value(); resume.wait_for(5s); }
            return false;
        });
        blocker.flush();
        fs::remove(receipt);
        armed.store(true);
        write(request.root / "node_modules/hold.ts", "excluded");
        check(entered.get_future().wait_for(5s) == std::future_status::ready, "handoff stream did not pause");
        auto repair = std::async(std::launch::async, [&] { return fresh(request, recovered_identity); });
        const auto completed = repair.wait_for(2s);
        release.set_value();
        const auto repaired = repair.get();
        check(completed == std::future_status::ready, "qualification waited for an optional event stream");
        if (repaired.value("phase", "") != "current" || hit(repaired))
            throw std::runtime_error("full recovery failed without native events: " + repaired.dump());
        check(repaired.at("refresh_work").at("live_checks_reused") == false,
              "unavailable events allowed reuse after receipt removal");
        const auto replacement_id = repaired.at("live_qualification").get<std::string>();
        check(replacement_id != recovered_identity && reused(replacement_id) && !reused(recovered_identity),
              "independent verification lost the new handoff or admitted the previous receipt");
    }
#endif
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

void resident_settings_replacement(const fs::path& base, const fs::path& profiles) {
    auto request = project(base, profiles, "reader-settings", 37);
    const auto settings = request.home / "projects" / digest(request.root.string()) / "config";
    const auto moved = base / "original-settings";
    std::shared_ptr<LocalQuerySession> reader;
    const auto prepare = [&] {
        reader.reset();
        request.command = "status";
        request.query_session = &reader;
        check(local_project(request).at("ok") && reader, "resident preparation failed");
        request.query_session = nullptr;
    };
    prepare();
    check(reader->execute(request).at("ok"), "initial resident authority was rejected");
    fs::rename(settings, moved);
    ensure_private_directory(settings, true);
    // A private, byte-identical copy still belongs to another directory.
    check(write_private_archive(settings / "state.json", read_text(moved / "state.json", kMaximumStateBytes, true)),
          "could not create replacement configuration");
    try {
        (void)reader->execute(request);
        throw std::runtime_error("resident accepted a replacement configuration directory");
    } catch (const Error& error) {
        check(error.code == "directory-changed", "settings replacement returned the wrong refusal");
    }
    fs::remove_all(settings);
    fs::rename(moved, settings);
    prepare();
    check(reader->execute(request).at("ok"), "restored configuration did not requalify");
}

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
#ifdef __APPLE__
void image_digest_delayed_delivery(const fs::path& base) {
    const auto directory = base / "image-delayed-delivery";
    ensure_private_directory(directory, true);
    const auto binary = directory / "image";
    write(binary, "first-image");
    const auto stamp = fs::last_write_time(binary);
    std::atomic<bool> armed{false};
    std::promise<void> entered, release;
    const auto released = release.get_future().share();
    LocalChanges blocker({directory}, [&](const fs::path&, bool) {
        if (armed.exchange(false)) { entered.set_value(); released.wait(); }
        return true;
    });
    struct Release {
        std::promise<void>& signal;
        bool sent = false;
        ~Release() { if (!sent) signal.set_value(); }
    } guard{release};
    check(qualification_image_digest(binary, true) == digest("first-image"), "initial image mismatch");
    blocker.flush();
    armed.store(true);
    write(directory / "other", "hold shared delivery");
    check(entered.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready,
          "failed to delay image event delivery");
    write(binary, "other-image");
    fs::last_write_time(binary, stamp);
    auto probe = std::async(std::launch::async, [&] { return qualification_image_digest(binary, true); });
    const auto status = probe.wait_for(std::chrono::seconds(2));
    release.set_value();
    guard.sent = true;
    check(probe.get() == digest("other-image"), "undelivered image change reused the old digest");
    check(status == std::future_status::ready, "full image read waited for optional cache delivery");
    blocker.flush();
    check(qualification_image_digest(binary, true) == digest("other-image"), "late drain restored a stale hash");
}
#endif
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
    const auto& timings = before.at("refresh_work");
    double measured = 0;
    for (const auto* phase : {"metadata_open_ms", "metadata_verify_ms", "metadata_close_ms"}) {
        const auto ms = timings.at(phase).get<double>();
        check(ms >= 0, "negative idle phase duration");
        measured += ms;
    }
    check(measured <= timings.at("metadata_reconciliation_ms").get<double>() + 0.001,
          "idle timing counted an overlapping phase twice");
    double parts = 0;
    for (const auto* phase : {"metadata_selection_ms", "metadata_stamps_ms", "metadata_links_ms", "metadata_outputs_ms"}) {
        const auto ms = timings.at(phase).get<double>();
        check(ms >= 0, "negative metadata subphase");
        parts += ms;
    }
    check(parts <= timings.at("metadata_verify_ms").get<double>() + 0.001,
          "checkpoint subphases exceed the enclosing verification");
    check(timings.at("metadata_files").is_number_unsigned() &&
          timings.at("metadata_classification_reads").is_number_unsigned() &&
          timings.at("metadata_classification_bytes").is_number_unsigned(),
          "idle scan counts are missing");
    check(timings.contains("metadata_user_ms") == timings.contains("metadata_system_ms"),
          "incomplete worker CPU interval");
    if (timings.contains("metadata_user_ms"))
        check(timings.at("metadata_user_ms") >= 0 && timings.at("metadata_system_ms") >= 0, "negative worker CPU time");
    LocalRefreshSession::CheckpointTimings compact;
    compact.verify = 1.0;
    compact.checks.emplace();
    compact.cpu = RefreshCpu{0.25, 0.5};
    Json constrained = Json::object();
    compact.append_to(constrained, 1024);
    check(constrained == Json{{"metadata_verify_ms", 1.0}}, "bounded diagnostics displaced the outer timing");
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
    const auto& retry_work = fresh.at("refresh_work");
    check(retry_work.contains("metadata_open_ms") && !retry_work.contains("metadata_verify_ms") &&
          !retry_work.contains("metadata_files") && !retry_work.contains("metadata_selection_ms") &&
          !retry_work.contains("metadata_user_ms") &&
          !retry_work.contains("metadata_close_ms") && !retry_work.contains("metadata_reconciliation_ms"),
          "forced requalification did not record just its own opening wait");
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
void session_generation_fences(const fs::path& base, const fs::path& profiles) {
    namespace core = shin::context;
    const auto request = project(base, profiles, "session-proof", 37);
    const auto workspace = request.home / "projects" / digest(request.root.string());
    auto frame = local_rpc::reply("session-proof");
    const std::string task = "Review quotaLimit";
    frame.update({{"root", request.root.string()}, {"home", request.home.string()},
        {"root_identity", directory_identity(request.root)}, {"workspace_identity", directory_identity(workspace, true)},
        {"command", "checkpoint"}, {"session_id", digest("session-proof")},
        {"query", ""}, {"path", ""}, {"record", ""}, {"snapshot", ""},
        {"session", {{"task_id", digest(task)}, {"task", task},
            {"draft", mcp_session_draft({{"queries", Json::array({"quotaLimit"})}}, task, "Reviewed limits")}}}});
    // Check the actual Core counter independently of the transport report.
    const auto before = core::generation_execution_count();
    const auto saved = execute_local_worker_read(frame);
    check(saved.at("ok") && saved.at("result").at("baseline").at("index_current") == true,
          "worker failed to checkpoint a qualified generation");
    frame["command"] = "resume";
    frame["session"].erase("draft");
    const auto resumed = execute_local_worker_read(frame);
    check(resumed.at("ok") && resumed.at("result").at("revision") == saved.at("result").at("revision") &&
          resumed.at("result").at("session").at("index_current") == true,
          "worker did not resume the original generation");
    check(core::generation_execution_count() == before, "session worker regenerated qualified output");
    // An absent private receipt forces normal qualification. A constant zero
    // in the worker result would hide the real cost of this path.
    fs::remove(workspace / "qualification/state.json");
    const auto fallback = execute_local_worker_read(frame);
    const auto generated = core::generation_execution_count() - before;
    check(fallback.at("ok") && generated > 0 &&
          fallback.at("result").at("work_performed").at("full_generations") == generated,
          "missing receipt did not report the actual qualification work");

    core::RuntimeOptions options;
    options.root = request.root;
    options.out_root = workspace / "index";
    options.profile_dir = profiles;
    options.profile = core::make_profile("generic-source", profiles);
    const auto lock = core::lock_index_for_read(options.out_root);
    auto admission = core::GenerationAdmission::reuse(options, core::generation_fingerprint(options));
    check(admission != nullptr, "missing session admission");
    const auto inventory = core::observe_worktree(options);
    const auto refused = [&](const core::WorktreeInventory& observed) {
        try { (void)admission->assess_session(options, observed); }
        catch (const core::CliError& error) {
            if (error.code() == "generation-admission-changed" || error.code() == "file-changed-during-verification") return;
            throw;
        }
        throw std::runtime_error("session trusted a mismatched generation");
    };
    refused(inventory); // No loaded snapshot.
    {
        const auto other = project(base, profiles, "different-generation", 38);
        auto foreign = options;
        foreign.root = other.root;
        foreign.out_root = other.home / "projects" / digest(other.root.string()) / "index";
        const auto other_lock = core::lock_index_for_read(foreign.out_root);
        options.generated_snapshot = core::GeneratedSnapshot::load(foreign);
        refused(inventory);
        options.generated_snapshot.reset();
    }
    options.generated_snapshot = core::GeneratedSnapshot::load(options);
    const auto current = admission->assess_session(options, inventory);
    check(current.fully_verified && current.snapshot_id == options.generated_snapshot->id(), "wrong session snapshot");
    auto incomplete = inventory;
    incomplete.source_facts.clear();
    refused(incomplete);
    const auto manifest = options.out_root / core::kGeneratedDir / "manifest.json";
    const auto bytes = core::read_file(manifest);
    const auto modified = fs::last_write_time(manifest);
    auto corrupt = bytes;
    corrupt.front() = '!';
    write(manifest, corrupt);
    fs::last_write_time(manifest, modified);
    refused(inventory);
    write(manifest, bytes);

    // Use a fresh admission after restoring the output, so the following
    // refusals can only be explained by the source change.
    admission = core::GenerationAdmission::reuse(options, core::generation_fingerprint(options));
    check(admission && admission->assess_session(options, inventory).fully_verified,
          "restored generation could not be admitted");
    const auto source = request.root / "quota.cpp";
    const auto stamp = fs::last_write_time(source);
    write(source, "int quotaLimit() { return 38; }\n");
    fs::last_write_time(source, stamp);
    refused(inventory);
    refused(core::observe_worktree(options));
}

void cold_image_admission(const fs::path& base, const fs::path& profiles) {
    namespace core = shin::context;
    LocalProjectRequest request;
    request.root = base / "large-reader";
    request.home = base / "large-reader-home";
    request.profile_dir = profiles;
    request.profile_dir_explicit = true;
    ensure_private_directory(request.root, true);
    ensure_private_directory(request.home, true);
    std::string records;
    for (int i = 0; i < 540; ++i)
        records += "route" + std::to_string(i % 31) + " article" + std::to_string(i % 73) +
                   " collection" + std::to_string(i % 49) + " alpha beta keep lines tidy.\n";
    for (int i = 0; i < 160; ++i)
        write(request.root / ("unit-" + std::to_string(i) + ".txt"), records);
    request.command = "init";
    check(local_project(request).at("local_ready") == true, "cold reader fixture was not published");
    const auto directory = request.home / "projects" / digest(request.root.string()) / "observer/source-cache";
    fs::path image;
    for (const auto& item : fs::directory_iterator(directory))
        if (item.path().extension() == ".sqlite") image = item.path();
    check(!image.empty() && fs::file_size(image) >= core::kConcurrentSnapshotBytes, "small cold image fixture");
    request.command = "status";
    std::shared_ptr<LocalQuerySession> reader;
    LocalLiveQualification live;
    request.query_session = &reader;
    request.live_qualification = &live;
    live.allow_cache_overlap = true;
    const auto enough = core::worker_count_for_items(2) > 1 &&
                        local_refresh_descriptor_headroom(kRefreshActiveDescriptorReserve);
    check(local_project(request).at("ok") && reader, "cold reader failed to open");
    const auto ready = reader->description();
    check(!live.reused && live.source_audit_ms > 0 &&
          (!enough || (live.cache_overlap_ms > 0 && ready.value("source_cache_preloaded", false))),
          "cold preparation missed the image or trusted a prior live verdict");
    if (!enough) return;
    reader.reset();
    {
        core::ScopedWorkerLimit serial(1);
        check(local_project(request).at("ok") && reader && live.cache_overlap_ms == 0 &&
              !reader->description().value("source_cache_preloaded", false) &&
              reader->description().at("snapshot_id") == ready.at("snapshot_id"),
              "single-worker opening started a helper or returned a different generation");
        reader.reset();
    }
    // After the helper has joined, replace bytes before the reader reopens
    // the published slot. The earlier integrity result cannot authorize it.
    bool changed = false;
    request.maintenance_progress = [&](const std::string& stage) {
        if (stage != "reader-source-cache") return;
        auto bytes = core::read_file(image);
        bytes.back() ^= 1;
        write(image, bytes);
        changed = true;
    };
    bool denied = false;
    try { (void)local_project(request); }
    catch (const core::CliError& error) { denied = error.code() == "source-cache-file-changed"; }
    catch (const Error& error) { denied = error.code == "source-cache-file-changed"; }
    check(changed && denied && !reader, "a replaced cache entered a cold reader");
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
    check(audit->scanned_files == 3, "shared inventory must cover every selected file");
    const auto shared = core::inspect_generated_kb_health(options, true);
    check(ordinary.counts.errors == 0 && shared.counts.errors == ordinary.counts.errors &&
          shared.counts.facts == ordinary.counts.facts, "shared inventory changed doctor verdict");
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
        if (turn == 3) {
#ifdef __APPLE__
            // Wait past the former idle polling interval. Socket input must
            // still wake the same child with its checkpoint intact.
            std::this_thread::sleep_for(std::chrono::milliseconds(1150));
#endif
            slept = 500; // Idle sleep is not interruption of an active check.
        }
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
void final_verification_races(const fs::path& base, const fs::path& profiles) {
    namespace core = shin::context;
    for (const std::string kind : {"edit", "output", "both", "authority"}) {
        auto request = project(base, profiles, "final-" + kind, 14);
        const auto workspace = request.home / "projects" / digest(request.root.string());
        const auto previous = read_text(workspace / "state.json", 65536, true);
        const auto source = request.root / "quota.cpp";
        const auto output = workspace / "index" / core::kGeneratedDir / "documents.jsonl";
        auto frame = payload(request);
        frame["diagnostics"] = true;
        LocalRefreshWorker worker;
        bool injected = false;
        const auto result = worker.execute(frame, [] { return false; }, [&](const Json& progress) {
            if (progress.value("stage", "") != "final-verification" || injected) return;
            const auto replace = [](const fs::path& path, const std::string& bytes) {
                const auto stamp = fs::last_write_time(path);
                write(path, bytes);
                fs::last_write_time(path, stamp);
            };
            if (kind != "output") replace(source, "int quotaLimit() { return 42; }\n");
            if (kind == "output" || kind == "both") {
                auto bytes = core::read_file(output);
                bytes.at(0) = '!';
                replace(output, bytes);
            }
            if (kind == "authority") {
                const auto path = workspace / "config/state.json";
                auto config = parse_json(read_text(path, 65536, true));
                config["unauthorized_extra"] = true;
                write(path, config.dump());
            }
            injected = true;
        });
        check(injected && !result.value("ok", false) && !hit(result), "final verification accepted a race");
        check(read_text(workspace / "state.json", 65536, true) == previous, "failed check advanced the binding");
        const auto code = result.at("error").at("code");
        if (kind == "edit") {
            check(code == "file-changed-during-verification", "an edit blocked automatic refresh");
            check(current(worker, request).at("observation").at("snapshot_id") != parse_json(previous).at("prepared_snapshot"),
                  "new bytes did not qualify after the edit");
            request.command = "query";
            request.query = "quotaLimit";
            check(local_project(request).at("source_context").get<std::string>().find("return 42") != std::string::npos,
                  "refresh served the superseded bytes");
        } else if (kind == "authority") {
            check(code == "refresh-authority-changed", "an edit hid an authority change");
        } else {
            check(code == "generation-admission-changed", "publication damage became a source retry");
        }
    }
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
    bool reached_doctor = false;
    const auto result = worker.execute(work, [] { return false; }, [&](const Json& frame) {
        if (frame.value("stage", "") == "validation-doctor") reached_doctor = true;
        if (frame.value("stage", "") != "candidate-validation") return;
        generations = core::generation_execution_count();
        write(source, "int quotaLimit() { return 69; }\n");
    });
    check(generations.has_value(), "test did not reach the bootstrap edit");
    check(core::generation_execution_count() == *generations,
        "superseded bootstrap ran an independent generation");
    check(!reached_doctor, "superseded bootstrap reached a later gate");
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
#ifdef __APPLE__
            stage = "delayed candidate events";
            delayed_candidate_events(fixture.path, profiles);
#endif
            return 0;
        }
        if (argc == 3 && std::string_view(argv[2]) == "--metadata-audit") {
            stage = "cold image admission";
            cold_image_admission(fixture.path, profiles);
            stage = "closing profile handoff";
            closing_profile_handoff(fixture.path, profiles);
            stage = "current generation final verification";
            final_verification_races(fixture.path, profiles);
#ifdef __APPLE__
            stage = "wide publication handoff";
            wide_publication_handoff(fixture.path, profiles);
            stage = "delayed first selection";
            delayed_first_selection(fixture.path, profiles);
            stage = "delayed reader events";
            delayed_reader_events(fixture.path, profiles);
            for (const auto* boundary : {"reader-watch", "reader-final-verification"}) {
                stage = boundary;
                delayed_reader_open(fixture.path, profiles, boundary, false);
                delayed_reader_open(fixture.path, profiles, boundary, true);
            }
            stage = "delayed cold observation";
            delayed_cold_observation(fixture.path, profiles);
            stage = "delayed idle events";
            delayed_idle_events(fixture.path, profiles, DeliveryCase::idle);
            stage = "change during delayed delivery";
            delayed_idle_events(fixture.path, profiles, DeliveryCase::change);
            stage = "change during a pending drain";
            delayed_idle_events(fixture.path, profiles, DeliveryCase::pending);
            stage = "delayed retry events";
            delayed_retry_events(fixture.path, profiles);
#endif
            stage = "session generation and live content";
            session_generation_fences(fixture.path, profiles);
            stage = "compacted metadata and shared source audit";
            compact_metadata_and_reader_audit(fixture.path, profiles);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[2]) == "--descriptor-pressure") {
            descriptor_pressure(fixture.path, profiles);
            return 0;
        }
        const auto handoff = [&] {
            stage = "verified handoff";
            verified_handoff(fixture.path, profiles);
            stage = "manifest drift after receipt loss";
            recover_manifest_drift(fixture.path, profiles);
            stage = "local link drift";
            derived_output_rebuild_boundaries();
            recover_local_link_drift(fixture.path, profiles);
#ifndef _WIN32
            stage = "component links";
            component_links(fixture.path);
#endif
            stage = "monitor root replacement";
            monitor_root_replacement(fixture.path, profiles);
            stage = "resident settings replacement";
            resident_settings_replacement(fixture.path, profiles);
        };
        const std::string_view mode = argc == 3 ? argv[2] : "";
        if (mode == "--handoff") {
            handoff();
            stage = "canonical authority";
            canonical_authority(fixture.path, profiles);
            return 0;
        }
        if (argc == 3 && mode != "--worker" && mode != "--image-digest") return 2;
        stage = "image digest";
        image_digest_is_fenced(fixture.path);
#ifdef __APPLE__
        stage = "delayed image events";
        image_digest_delayed_delivery(fixture.path);
#endif
        stage = "image directory events";
        image_digest_directory_events(fixture.path);
        if (mode == "--image-digest") return 0;
        stage = "project setup";
        const auto first = project(fixture.path, profiles, "first", 17), second = project(fixture.path, profiles, "second", 99);
        stage = "qualification progress";
        qualification_progress(first);
        if (mode != "--worker") handoff();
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
        if (mode != "--worker") {
            stage = "canonical authority";
            canonical_authority(fixture.path, profiles);
        }
        stage = "monitor and cancellation";
        lost_monitor_and_cancellation(worker, first);
        stage = "descriptor pressure";
        descriptor_pressure(fixture.path, profiles);
        std::cout << "idle reuse, source/membership, authority/output, monitor loss and cancellation passed\n";
    } catch (const Error& error) { std::cerr << stage << ": " << error.code << ": " << error.what() << '\n'; return 1; }
    catch (const std::exception& error) { std::cerr << stage << ": " << error.what() << '\n'; return 1; }
}
