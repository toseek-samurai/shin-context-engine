#include "context_internal.h"
#include "generated_io.h"
#include "generated_snapshot.h"
#include "source_relations.h"

#include <chrono>

namespace shin::context {
namespace {

void expect(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error("inspect: " + message);
}

template <typename Callback>
void rejects(Callback callback, const std::string& code) {
    try { callback(); }
    catch (const CliError& error) {
        expect(error.code() == code, "expected " + code + ", got " + error.code());
        return;
    }
    throw std::runtime_error("inspect: expected rejection " + code);
}

class Fixture {
public:
    explicit Fixture(const fs::path& parent) : base(parent / ("inspect-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()))) {
        options.root = base / "source";
        options.out_root = base / "index";
        options.profile.id = "inspect-fixture";
        options.profile.config_hash = "inspect-fixture-v1";
        options.profile.root_files = {"README.md"};
        options.profile.source_fact_roots = {"src"};
        options.profile.source_fact_extensions = {".cpp"};
        options.profile.source_fact_extractors = {"language"};
        write("README.md", "# Fixture\n\n## Outline\n\nPublished document.\n");
    }
    ~Fixture() { std::error_code error; fs::remove_all(base, error); }
    void write(const fs::path& path, const std::string& content) {
        fs::create_directories((options.root / path).parent_path());
        std::ofstream stream(options.root / path);
        stream << content;
        stream.close();
        expect(!stream.fail(), "write fixture");
    }
    void publish() {
        const auto generated = generate_outputs(options.profile, options.root);
        shin::generated_io::IndexLock lock(options.out_root, shin::generated_io::LockMode::exclusive,
                                           shin::generated_io::LockTarget::writer);
        shin::generated_io::publish_snapshot(options.out_root, kGeneratedDir, generated.files);
    }
    fs::path base;
    RuntimeOptions options;
};

void inspect_analysis_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".ts", ".tsx", ".js", ".py", ".cpp"};
    f.write("src/index.ts",
        "export * from './lib';\n"
        "export { default as Save, type Options } from './actions.js';\n"
        "export { build } from './lib';\n");
    f.write("src/lib/index.ts",
        "import { commit as apply } from '../actions';\n"
        "export { apply as build };\n"
        "export default apply;\n");
    f.write("src/actions.ts",
        "export interface Options { name: string }\n"
        "export const limit = 10;\n"
        "export function commit() {\n  return limit;\n}\n"
        "export default commit;\n");
    f.write("src/a.ts", "export const id = 1; export default id;\n");
    f.write("src/b.ts", "export const id = 2;\n");
    f.write("src/conflict.ts", "export * from './a'; export * from './b';\n");
    f.write("src/override.ts", "export * from './a'; export * from './b'; export {id} from './b';\n");
    f.write("src/cycle.ts", "export * from './cycle'; export const local = true;\n");
    f.write("src/unknown.ts", "export { external } from 'pkg'; export * from '../private';\n");
    f.write("private.ts", "export const notScanned = true;\n");
    f.write("src/main.ts", "import {commit} from './actions';\n"
        "export function store() { return commit() }\n"
        "export function route() { return store() }\n"
        "export function pass() { enqueue(commit) }\n");
    f.write("src/save.test.ts", "import {commit} from './actions';\ncommit();\n");
    f.write("src/route.test.ts", "import {route} from './main';\nexport function exercise() { route() }\n");
    f.write("src/overload.cpp", "int run(int n) { return n; }\n"
        "double run(double n) { return n; }\n");
    f.write("src/merged.ts", "export const Key = Symbol();\nexport type Key = typeof Key;\n"
            "export function count(x: number): number;\nexport function count(x: number) { return x; }\n");
    f.write("src/delegated.ts", "export type { Key } from './merged';\n");
    f.write("src/group.ts", "export class Group {\n  apply() {\n    return 2;\n  }\n}\n");
    f.write("src/instantiate.ts", "import {Group} from './group'; new Group();\n");
    std::string package;
    for (int i = 0; i < 32; ++i) {
        const auto id = std::to_string(i);
        f.write("src/unit" + id + ".ts", "export const item = " + id + ";\n");
        package += "export { item as named" + id + " } from './unit" + id + "';\n";
    }
    f.write("src/entry.ts", package);
    f.write("src/huge.ts", "export function large() {\n  return '" + std::string(2000, 'x') + "';\n}\n");
    f.write("src/mod.py", "def evaluate(x):\n    return x ** 2\n");
    std::string wide;
    for (int i = 0; i < 55; ++i) wide += "export const entry" + std::to_string(i) + " = 1;\n";
    f.write("src/wide.ts", wide);
    f.publish();
    const auto snapshot = GeneratedSnapshot::load(f.options);
    RetrievalSession warm(snapshot, true);
    const Json surface{{"view", "surface"}}, context{{"view", "context"}};
    const auto inspect = [&](std::string file, std::string symbol = "", Json args = nullptr, std::string cursor = "") {
        auto result = warm.inspect("src/" + file, symbol, cursor, args.is_null() ? surface : args);
        expect(result.dump(2).size() < 65536 && result.at("analysis").dump(0).size() <= 6144, "analysis budget");
        return result.at("analysis");
    };
    const auto api = inspect("index.ts");
    expect(api.at("gaps").empty() && api.at("observed") == 3, "export count without star default");
    const auto& names = api.at("items");
    expect(names[0].at("name") == "Options" && names[0].at("export_kind") == "type" &&
           names[1].at("name") == "Save" && names[1].at("declared_name") == "commit" &&
           names[2].at("name") == "build" && names[2].at("path") == "src/actions.ts" &&
           names[2].at("via").size() == 3, "named export, import alias and type export");
    expect(inspect("conflict.ts").at("items")[0].at("status") == "ambiguous-export", "star conflict");
    expect(inspect("override.ts").at("items")[0].at("path") == "src/b.ts", "explicit export wins");
    expect(inspect("cycle.ts").dump().find("\"cycle\"") != std::string::npos, "cycle reported");
    const auto missing = inspect("unknown.ts");
    expect(!missing.at("gaps").empty() && missing.dump().find("notScanned") == std::string::npos,
           "no external or excluded module reads");
    rejects([&] { warm.inspect("private.ts", "", "", surface); }, "source-read-unknown-file");
    const auto value = inspect("actions.ts", "limit", context);
    expect(value.at("items")[0].at("line") == 2, "top-level constant");
    const auto body = inspect("huge.ts", "large", context).at("items")[0];
    expect(body.at("text_status") == "prefix" && body.at("shown_end_line") == 1 &&
           body.at("end_line") == 3 && body.at("text") == "export function large() {\n", "verified signature");
    const auto ambiguous = inspect("overload.cpp", "run", context);
    expect(ambiguous.at("observed") == 2 && !ambiguous.at("gaps").empty() &&
           ambiguous.at("items")[0].at("role") == "candidate", "overload requires selection");
    const auto second = inspect("overload.cpp", "run", {{"view", "context"}, {"line", 2}});
    expect(second.at("items")[0].at("text") == "double run(double n) { return n; }\n", "overload by line");
    expect(inspect("mod.py", "evaluate", context).at("items")[0].at("end_line") == 2, "Python target");
    const Json edit{{"start_line", 4}, {"end_line", 4}};
    const Json impact{{"view", "impact"}, {"changes", Json::array({edit, edit, Json{{"deleted", true}}})}};
    const auto review = inspect("actions.ts", "", impact);
    expect(review.at("declarations") == 1 && review.at("direct_sites") == 3 &&
           review.at("test_or_example_sites") == 1, "changes deduplicated without losing callback or test");
    expect(review.at("items").back().at("role") == "indirect" &&
           review.at("items").back().at("chains").at("distinct_owners_by_hop") == Json::array({1, 1, 1}),
           "callback does not extend a call chain");
    const auto& chain = review.at("items").back().at("chains");
    expect(test_or_example("src/ServerTests.java") && test_or_example("api/RouteTest.cs") &&
           test_or_example("test_route.py") && test_or_example("api/route_test.py") &&
           !test_or_example("src/test_utils/route.py") && !test_or_example("test_bridge.cpp") &&
           !test_or_example("src/api.test.data/main.py"), "classify test leaves and explicit test directories");
    const auto& tests = chain.at("test_or_example_witnesses");
    expect(chain.at("depth_reached") == true && chain.at("budget_exhausted") == false &&
           tests.at("execution") == "not-run" && tests.at("examples").size() == 1 &&
           tests.at("examples")[0].size() == 3 && tests.at("examples")[0][2].at("path") == "src/route.test.ts" &&
           tests.at("examples")[0][2].at("use_line") == 2,
           "a changed declaration needs a static path to a test, without claiming execution");
    expect(review.at("gaps") == Json::array({"deleted-source"}), "deletion needs a previous snapshot");
    rejects([&] { inspect("actions.ts", "", {{"view", "impact"}, {"changes", Json::array({
        Json{{"start_line", 7}, {"end_line", 7}}})}}); }, "invalid-inspect-view");
    const auto merged = inspect("merged.ts");
    expect(merged.at("items")[0].at("export_kind") == "type-and-value" &&
           merged.at("items")[0].at("type_line") == 2 && merged.at("items")[1].at("line") == 4,
           "type and value namespaces, overloaded implementation");
    expect(inspect("delegated.ts").at("items")[0].at("line") == 2, "type-only alias retains type location");
    const auto changed_line = [&](int n) {
        return inspect("group.ts", "", {{"view", "impact"},
            {"changes", Json::array({Json{{"start_line", n}, {"end_line", n}}})}});
    };
    expect(changed_line(1).at("direct_sites") == 1 && changed_line(3).at("direct_sites") == 0 &&
           changed_line(3).at("items")[0].at("name") == "apply", "method change does not select its entire class");
    std::string continuation;
    std::size_t delivered = 0;
    do {
        const auto batch = inspect("entry.ts", "", surface, continuation);
        expect(batch.at("gaps").empty() && batch.at("offset") == delivered && batch.at("observed") == 32,
               "resolve only the modules needed for this page");
        delivered += batch.at("items").size();
        continuation = batch.at("next_cursor").is_null() ? "" : batch.at("next_cursor").get<std::string>();
    } while (!continuation.empty());
    expect(delivered == 32, "late exports survive the module cap");
    const auto page = inspect("wide.ts");
    auto next = page.at("next_cursor");
    rejects([&] { inspect("index.ts", "", surface, next); }, "invalid-inspect-cursor");
    rejects([&] { inspect("wide.ts", "entry0", context, next); }, "invalid-inspect-cursor");
    std::set<std::string> all;
    auto current = page;
    for (;;) {
        for (const auto& item : current.at("items")) expect(all.insert(item.at("name")).second, "page duplicate");
        if (current.at("next_cursor").is_null()) break;
        current = inspect("wide.ts", "", surface, current.at("next_cursor"));
    }
    expect(all.size() == 55, "all exports across pages");
    {
        RetrievalSession disk(f.options, true);
        expect(disk.inspect("src/index.ts", "", "", surface).at("analysis") == api, "resident surface parity");
    }
    f.write("src/actions.ts", "export function commit() {return false;}\n");
    rejects([&] { inspect("index.ts"); }, "source-read-hash-mismatch");
    rejects([&] { inspect("actions.ts", "commit", context); }, "source-read-hash-mismatch");
}

void inspect_checks(const fs::path& parent) {
    Fixture fixture(parent);
    const std::string path = "src/pipeline space.cpp";
    fixture.write(path, "int acquire_pending() {\n return 1;\n}\n\n"
                        "int confirm_delivery() {\n return 2;\n}\n\n"
                        "int record_failure() {\n return 3;\n}\n");
    fixture.write("src/pipeline.cpp", "int unrelated() { return 4; }\n");
    fixture.publish();
    auto snapshot = GeneratedSnapshot::load(fixture.options);
    Json outline;
    {
        RetrievalSession disk(fixture.options, true), resident(snapshot, true);
        outline = disk.inspect(path);
        expect(outline == resident.inspect(path), "cold/warm exact parity");
        expect(outline.at("coverage").at("complete") == true, "complete small inventory");
        std::set<std::string> symbols;
        int previous = 0;
        for (const auto& row : outline.at("records")) {
            expect(row.at("path") == path, "literal path, no neighbor records");
            expect(row.at("start_line").get<int>() >= previous, "physical order");
            previous = row.at("start_line");
            expect(!row.contains("summary") && !row.contains("score") && !row.contains("indexed_text"), "metadata only");
            if (row.contains("symbol_name")) {
                symbols.insert(row.at("symbol_name"));
                expect(row.contains("range_origin") && row.contains("span_hash"), "source provenance");
            }
        }
        expect(symbols == std::set<std::string>{"acquire_pending", "confirm_delivery", "record_failure"}, "discover declarations");
        const auto syntax = disk.inspect("src/pipeline.cpp");
        expect(syntax == resident.inspect("src/pipeline.cpp"), "one-line cold/warm parity");
        expect(syntax.at("records").size() == 1 &&
               syntax.at("records").at(0).at("range_origin") == "syntax" &&
               syntax.at("records").at(0).at("record_type") == "cpp-function" &&
               syntax.at("records").at(0).at("symbol_name") == "unrelated",
               "one-line function is an observed syntax declaration");
        expect(!disk.inspect("README.md").at("records").empty(), "document sections supported");
        const auto absent = disk.inspect("src/not-enrolled.cpp");
        expect(absent.at("records").empty() && absent.at("coverage").at("complete") == true, "empty means no indexed records");
        for (const std::string bad : {"", "/tmp/x", "../x", "src/../x", "./README.md", "src//x", "src/x\n"})
            rejects([&] { (void)disk.inspect(bad); }, "invalid-inspect-path");
    }
    fixture.write(path, "int changed() { return 0; }\n");
    rejects([&] { (void)RetrievalSession(fixture.options, true); }, "stale-index");
    RetrievalSession resident(snapshot, false);
    const auto old = resident.inspect(path);
    expect(old.at("records") == outline.at("records"), "immutable resident inventory after source changes");
    expect(old.at("index_freshness").at("current") == false, "no fabricated currentness");
    {
        std::ofstream corrupt(fixture.options.out_root / kGeneratedDir / "facts.jsonl", std::ios::app);
        corrupt << "corrupt\n";
    }
    bool rejected = false;
    try { (void)RetrievalSession(fixture.options, RetrievalSessionOpenMode::verified_snapshot); }
    catch (const std::exception&) { rejected = true; }
    expect(rejected, "corrupt disk publication rejected");
    expect(resident.inspect(path) == old, "resident bytes independent of publication corruption");
}

void inspect_limits(const fs::path& parent) {
    Fixture fixture(parent);
    std::string content;
    for (int i = 0; i < 150; ++i) content += "int operation_" + std::to_string(i) + "() {\n return 0;\n}\n";
    fixture.write("src/many.cpp", content);
    std::string document;
    for (int i = 0; i < 50; ++i) document += "## " + std::to_string(i) + std::string(2000, 'a') + "\n\nBody.\n\n";
    fixture.write("README.md", document);
    fixture.publish();
    const auto snapshot = GeneratedSnapshot::load(fixture.options);
    RetrievalSession disk(fixture.options, true), resident(snapshot, true);
    for (const std::string path : {"src/many.cpp", "README.md"}) {
        const auto result = disk.inspect(path);
        expect(result == resident.inspect(path), "bounded cold/warm parity");
        expect(result.at("coverage").at("complete") == false, "explicit truncation");
        expect(result.at("records").size() <= 64 && result.dump(2).size() + 1 <= 65536, "hard output limits");
        if (path == "src/many.cpp") expect(result.at("coverage").at("unprobed_records").is_null(), "unknown tail not guessed");
        else expect(result.at("coverage").at("omitted_probed_records").get<int>() > 0, "whole record byte omission");
    }
}

void inspect_relations_checks(const fs::path& parent) {
    Fixture fixture(parent);
    fixture.options.profile.source_fact_extensions = {".ts"};
    fixture.write("src/owner.ts", "import { dependency } from './dependency';\nimport './missing';\nexport const owner = dependency;\n");
    fixture.write("src/dependency.ts", "export const dependency = 2;\n");
    fixture.write("README.md", "# Fixture\n\n[Owner](src/owner.ts)\n");
    fixture.publish();
    const auto snapshot = GeneratedSnapshot::load(fixture.options);
    RetrievalSession disk(fixture.options, true), resident(snapshot, true);
    const auto owner = disk.inspect("src/owner.ts");
    expect(owner == resident.inspect("src/owner.ts"), "relation cold/warm parity");
    const auto& relations = owner.at("relations");
    expect(relations.at("complete") == true && relations.at("compiler_semantics") == false, "relation interpretation");
    bool outgoing = false, incoming = false;
    for (const auto& row : relations.at("items")) {
        expect(row.at("path") != "src/missing.ts", "unresolved is not a navigation edge");
        if (row.at("path") == "src/dependency.ts") {
            outgoing = row.at("direction") == "outgoing" && row.at("source_line") == 1;
        }
        if (row.at("path") == "README.md") incoming = row.at("direction") == "incoming";
    }
    expect(outgoing && incoming, "declared imports and document links visible: " + relations.dump());
    expect(disk.inspect("src/absent.cpp").at("relations").at("total") == 0, "absent path has no guessed links");
}

void inspect_relation_limits(const fs::path& parent) {
    Fixture fixture(parent);
    fixture.options.profile.source_fact_extensions = {".ts"};
    std::string source;
    for (int i = 0; i < 30; ++i) {
        const auto name = "unit" + std::to_string(i) + ".ts";
        source += "import './" + name + "';\n";
        fixture.write("src/" + name, "export const unit = 0;\n");
    }
    fixture.write("src/owner.ts", source);
    fixture.publish();
    RetrievalSession session(fixture.options, true);
    const auto result = session.inspect("src/owner.ts");
    const auto& links = result.at("relations");
    expect(links.at("total") == 30 && links.at("returned") == 16 && links.at("omitted") == 14 &&
           links.at("complete") == false, "link count cap is explicit");
    expect(links.dump(2).size() <= 8192 && result.dump(2).size() + 1 <= 65536, "link and envelope byte caps");
    const auto cursor = result.at("relation_page").at("next_cursor").get<std::string>();
    const auto tail = session.inspect("src/owner.ts", "", cursor);
    expect(tail.at("relation_page").at("offset") == 16 && tail.at("relation_page").at("remaining") == 0 &&
           tail.at("relation_page").at("next_cursor").is_null() && tail.at("relations").at("returned") == 14 &&
           tail.at("records").empty() && tail.at("coverage").at("probed_records") == 0 &&
           tail.at("coverage").at("unprobed_records").is_null(), "last page has just the remaining links");
    std::set<std::string> targets;
    for (const auto* page : {&result, &tail})
        for (const auto& link : page->at("relations").at("items")) targets.insert(link.at("target_path"));
    expect(targets.size() == 30 && session.inspect("src/owner.ts", "", cursor) == tail, "no gaps, stable replay");
    rejects([&] { (void)session.inspect("src/unit1.ts", "", cursor); }, "invalid-inspect-cursor");
    rejects([&] { (void)session.inspect("src/owner.ts", "Panel", cursor); }, "invalid-inspect-cursor");
    rejects([&] { (void)session.inspect("src/owner.ts", "", cursor + "0"); }, "invalid-inspect-cursor");
    rejects([&] { (void)session.inspect("src/owner.ts", "Panel*"); }, "invalid-inspect-symbol");
    rejects([&] { (void)session.inspect("src/owner.ts", std::string(129, 'a')); }, "invalid-inspect-symbol");
    Fixture wide(parent);
    wide.options.profile.source_fact_extensions = {".ts"};
    source.clear();
    const std::string prefix = std::string(180, 'a') + "/" + std::string(180, 'b') + "/";
    for (int i = 0; i < 20; ++i) {
        const auto name = prefix + "unit" + std::to_string(i) + ".ts";
        source += "import './" + name + "';\n";
        wide.write("src/" + name, "export const unit = 0;\n");
    }
    wide.write("src/owner.ts", source);
    wide.publish();
    RetrievalSession wide_session(wide.options, true);
    const auto bounded = wide_session.inspect("src/owner.ts");
    const auto& wide_links = bounded.at("relations");
    expect(wide_links.at("total") == 20 && wide_links.at("returned").get<int>() < 16 &&
           wide_links.at("complete") == false && wide_links.dump(2).size() <= 8192,
           "wide relation records honor separate byte budget");
    auto page = bounded;
    targets.clear();
    for (;;) {
        const auto& position = page.at("relation_page");
        expect(position.at("offset") == targets.size(), "resume after actual byte-capped page");
        for (const auto& edge : page.at("relations").at("items"))
            expect(targets.insert(edge.at("target_path")).second, "no repeated wide link");
        if (position.at("next_cursor").is_null()) break;
        page = wide_session.inspect("src/owner.ts", "", position.at("next_cursor"));
    }
    expect(targets.size() == 20, "all wide links delivered");
}

void inspect_component(const fs::path& parent) {
    Fixture fixture(parent), other(parent);
    const std::string path = "src/controls.tsx";
    const std::string definitions = "export function Row() {return <div />;}\n"
                                    "export function Panel() {return <aside />;}\n";
    std::string client = "import { Row as Cell, Panel } from './controls';\nconst rows = <>\n";
    for (int line = 0; line < 33; ++line) client += "<Cell /><Cell />\n";
    client += "<Panel /></>;\n";
    for (auto* f : {&fixture, &other}) {
        f->options.profile.source_fact_extensions = {".tsx"};
        f->write(path, definitions);
        f->write("src/page.tsx", client);
        f->write("src/page.test.tsx", client);
        f->publish();
    }
    std::string cursor;
    {
        RetrievalSession disk(fixture.options, true), warm(GeneratedSnapshot::load(fixture.options), true);
        const auto all = disk.inspect(path);
        const auto& items = all.at("relations").at("items");
        expect(items.at(0).at("target_symbol") == "Row" && items.at(1).at("target_symbol") == "Panel",
               "a second component gets a site before a second example for the first");
        const auto row = disk.inspect(path, "Row");
        expect(row == warm.inspect(path, "Row") && row.at("relation_page").at("total") == 33,
               "count unique non-test lines, including aliases");
        expect(disk.inspect(path, "Cell").at("relation_page").at("total") == 0 &&
               disk.inspect(path, "row").at("relation_page").at("total") == 0, "exact declaration spelling");
        cursor = row.at("relation_page").at("next_cursor");
        expect(disk.inspect(path, "Row", cursor) == warm.inspect(path, "Row", cursor), "cold and warm cursor parity");
        rejects([&] { (void)disk.inspect(path, "Panel", cursor); }, "invalid-inspect-cursor");
        RetrievalSession another(other.options, true);
        expect(another.freshness().snapshot_id == disk.freshness().snapshot_id, "identical project content");
        rejects([&] { (void)another.inspect(path, "Row", cursor); }, "invalid-inspect-cursor");
    }
    fixture.write(path, definitions + "// revision\n");
    fixture.publish();
    RetrievalSession changed(fixture.options, true);
    rejects([&] { (void)changed.inspect(path, "Row", cursor); }, "invalid-inspect-cursor");
}

}  // namespace
}  // namespace shin::context

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::runtime_error("expected fixture parent");
        shin::context::inspect_checks(argv[1]);
        shin::context::inspect_analysis_checks(argv[1]);
        shin::context::inspect_limits(argv[1]);
        shin::context::inspect_relations_checks(argv[1]);
        shin::context::inspect_relation_limits(argv[1]);
        shin::context::inspect_component(argv[1]);
        std::cout << "inspect: inventory, admission, immutable parity and bounds passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
