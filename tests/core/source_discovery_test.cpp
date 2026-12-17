#include "source_discovery.h"
#include "context_internal.h"
#include "generated_io.h"
#include "generated_snapshot.h"
#include "source_cache.h"
#include "source_context.h"
#include "source_routing.h"
#include "source_relations.h"
#include "incremental_sources.h"
#include "generation_admission.h"

#include <chrono>
#include <future>
#include <iostream>
#include <latch>
#include <tuple>
#ifdef _WIN32
#include "windows_private_acl.h"
#endif

namespace shin::context {
namespace {
void expect(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
template<typename Callback> void rejected(Callback callback, const std::string& code = "") {
    try { callback(); } catch (const CliError& error) {
        expect(code.empty() || error.code() == code, "unexpected refusal code");
        return;
    }
    throw std::runtime_error("expected source discovery refusal");
}
class Fixture {
public:
    explicit Fixture(const fs::path& parent) : base(parent / ("source-discovery-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()))) {
        options.root = fs::absolute(base / "root");
        options.out_root = fs::absolute(base / "index");
        options.profile.id = "source-discovery-fixture";
        options.profile.config_hash = "source-discovery-fixture-v1";
        options.profile.root_files = {"README.md"};
        options.profile.source_fact_roots = {"src"};
        options.profile.source_fact_extensions = {".cpp", ".sql", ".rsx"};
        options.profile.source_fact_extractors = {"language"};
        options.profile.source_fact_max_file_bytes = 2 * 1024 * 1024;
        write("README.md", "# Authentication boundary reference\n\nneedleExactMarker document only.\n");
    }
    ~Fixture() { std::error_code error; fs::remove_all(base, error); }
    void write(const std::string& path, const std::string& text) {
        fs::create_directories((options.root / path).parent_path());
        std::ofstream stream(options.root / path, std::ios::binary);
        stream << text;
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

void source_capacity_checks(const fs::path& parent) {
    // Extraction and discovery must share the reviewed file-count budget.
    // Empty sources make the >10k boundary independent of row/byte limits.
    Fixture capacity(parent);
    capacity.options.profile.source_fact_max_files = 10001;
    for (int i = 0; i < 10001; ++i)
        capacity.write("src/unit" + std::to_string(i) + ".sql", "");
    capacity.publish();
    const auto indexed = discover_source_candidates(capacity.options, {"unknownCapacityMarker"});
    expect(indexed.at("ok") == true && indexed.at("files") == 10001, "discovery honors source file budget above ten thousand");
}

void check(const fs::path& parent) {
    expect(source_search_projection("SqlRowWindow HTTPServer foo_bar a2B unchanged") ==
           "SqlRowWindow HTTPServer foo_bar a2B unchanged\nSql Row Window HTTP Server a2 B", "identifier projection");
    const std::string unicode = "\xd0\xba\xd0\xbe\xd0\xb4";
    expect(source_search_projection(unicode + " SqlRowWindow") == unicode + " SqlRowWindow\nSql Row Window",
           "raw non-ASCII text preserved");
    Fixture f(parent);
    f.write("src/auth.cpp", "// authentication boundary needleExactMarker\nint authorize() { return 1; }\n");
    f.write("src/query.sql", "SELECT uniquePayloadMarker FROM source_table;\n");
    f.write("src/empty.rsx", "");
    const std::string secret = "sk-" + std::string(64, 'Q');
    f.write("src/secret.cpp", "// privateMarker token = \"" + secret + "\";\n");
    f.publish();
    auto result = discover_source_candidates(f.options, {"needleExactMarker", "uniquePayloadMarker", "nonexistentZZUnique", "\" OR * NOT"});
    expect(result.at("ok") == true && result.at("redacted_files") == 1 && result.at("files") == 4, "source inventory and redaction");
    expect(result.at("results")[0].at("candidates")[0].at("path") == "src/auth.cpp", "source rather than document");
    expect(result.at("results")[1].at("candidates")[0].at("path") == "src/query.sql", "source without extracted declaration");
    expect(result.at("results")[2].at("candidates").empty(), "no lexical evidence means empty");
    expect(result.dump().find(secret) == std::string::npos, "no sensitive body");
    expect(result.at("results")[0].at("answer_complete") == false, "ranking is not answer proof");
    rejected([&] { discover_source_candidates(f.options, {}); });
    rejected([&] { discover_source_candidates(f.options, {std::string(4097, 'x')}); });
    rejected([&] { discover_source_candidates(f.options, {std::string("one\0two", 7)}); });
    std::string many_terms;
    for (int i = 0; i < 65; ++i) many_terms += "word" + std::to_string(i) + " ";
    rejected([&] { discover_source_candidates(f.options, {many_terms}); });
    prepare_freshness_cache(f.options);
    const auto modified = fs::last_write_time(f.options.root / "src/auth.cpp");
    const auto original = read_file(f.options.root / "src/auth.cpp");
    auto different = original;
    different.back() = ' ';
    f.write("src/auth.cpp", different);
    fs::last_write_time(f.options.root / "src/auth.cpp", modified);
    rejected([&] { discover_source_candidates(f.options, {"needleExactMarker"}); });
    f.write("src/auth.cpp", original);
    f.write("src/extra.sql", "SELECT added_file;\n");
    rejected([&] { discover_source_candidates(f.options, {"needleExactMarker"}); });
    fs::remove(f.options.root / "src/extra.sql");
    f.write("src/auth.cpp", "int changed() { return 0; }\n");
    rejected([&] { discover_source_candidates(f.options, {"needleExactMarker"}); });
    f.publish();
    fs::remove(f.options.root / "src/auth.cpp");
    fs::create_symlink("query.sql", f.options.root / "src/auth.cpp");
    rejected([&] { discover_source_candidates(f.options, {"needleExactMarker"}); });

    Fixture capped(parent);
    std::string repeated;
    for (int i = 0; i < 200; ++i) repeated += "SELECT boundedNeedle FROM independent_values;\n";
    for (int i = 0; i < 6; ++i)
        capped.write("src/unit" + std::to_string(i) + ".sql", repeated);
    capped.publish();
    result = discover_source_candidates(capped.options, {"boundedNeedle"});
    expect(result.at("results")[0].at("candidates").size() == 8, "candidate count cap");
    std::map<std::string, int> counts;
    for (const auto& row : result.at("results")[0].at("candidates"))
        expect(++counts[row.at("path").get<std::string>()] <= 2, "per file cap");
    capped.write("src/huge.cpp", std::string(2 * 1024 * 1024 + 1, ' '));
    capped.publish();
    rejected([&] { discover_source_candidates(capped.options, {"boundedNeedle"}); });
    capped.options.profile.source_fact_max_files = 1;
    capped.publish();
    rejected([&] { discover_source_candidates(capped.options, {"boundedNeedle"}); });

    Fixture identifiers(parent);
    identifiers.write("src/window.sql", "SELECT hasOperatorRowWindow, SqlPaginationMode FROM x;\n");
    identifiers.publish();
    const auto split = discover_source_candidates(identifiers.options, {"row window", "pagination", "SqlPaginationMode", "absentNeedle"});
    for (std::size_t i = 0; i < 3; ++i)
        expect(split.at("results")[i].at("candidates")[0].at("path") == "src/window.sql", "natural and exact identifier recall");
    expect(split.at("results")[3].at("candidates").empty(), "no invented lexical evidence");
}

void web_source_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".css", ".scss", ".html", ".htm", ".razor", ".cshtml"};
    const std::string css = "/* Keyboard focus belongs to the search field outline. */\r\n"
        ".lookup-field input:focus-visible { outline: none; }\r\n"
        ".lookup-field:focus-within { border-color: var(--accent); border-width: 2px; }\r\n";
    f.write("src/theme.css", std::string(1100, ' ') + "\r\n" + css);
    f.write("src/theme.scss", "$accent: blue;\n.scss-marker { color: $accent; }\n");
    f.write("src/page.html", "<!-- Static inventory filter -->\n<form class=\"inventory-filter\"><input type=\"search\"></form>\n");
    f.write("src/old.htm", "<main>LegacyMarkupMarker</main>\n");
    f.write("src/Panel.razor", "@page \"/inventory\"\n<!-- Inventory editor template -->\n<EditForm Model=\"entry\"><InputText @bind-Value=\"entry.Title\" /></EditForm>\n");
    f.write("src/Index.cshtml", "@model EditorModel\n<form asp-action=\"Save\">ServerViewMarker</form>\n");
    f.write("src/ignored.txt", "OutsideProfileMarker\n");
    const auto secret = "sk-" + std::string(64, 'Q');
    f.write("src/private.css", "/* cssSafeMarker */\n.cssHiddenMarker { content: \"" + secret + "\"; }\n");
    f.publish();
    const auto result = discover_source_candidates(f.options, {"lookup-field focus-within border-color",
        "Where is the search field focus outline?", "Где рамка фокуса поля поиска?", "scss-marker", "inventory-filter",
        "LegacyMarkupMarker", "Inventory editor template", "ServerViewMarker", "OutsideProfileMarker", "cssSafeMarker", "cssHiddenMarker"});
    const std::vector<std::string> owners = {"src/theme.css", "src/theme.css", "src/theme.css", "src/theme.scss",
        "src/page.html", "src/old.htm", "src/Panel.razor", "src/Index.cshtml"};
    for (std::size_t i = 0; i < owners.size(); ++i) {
        const auto& candidates = result.at("results")[i].at("candidates");
        expect(!candidates.empty() && candidates[0].at("path") == owners[i], ("web source owner: " + std::to_string(i)).c_str());
        const auto& row = candidates[0];
        const auto content = read_file(f.options.root / owners[i]);
        const auto start = row.at("byte_start").get<std::size_t>();
        const auto end = row.at("byte_end").get<std::size_t>();
        expect(row.at("range_origin") == "bounded-text-fallback" && end > start && end - start <= 1024 &&
            row.at("source_content_hash") == fnv1a64(content) && row.at("span_hash") == fnv1a64(content.substr(start, end - start)),
            "web source byte binding");
        if (i < 3) expect(content.substr(start, end - start).find("border-color") != std::string::npos,
                          "web focus property missing from selected fragment");
    }
    expect(result.at("results")[8].at("candidates").empty(), "profile exclusion bypassed for web text");
    expect(result.at("results")[9].at("candidates")[0].at("path") == "src/private.css" &&
        result.at("results")[10].at("candidates").empty() && result.at("redacted_files") == 1 &&
        result.dump().find(secret) == std::string::npos, "web source search retains safe lines and excludes masked lines");
    const auto& scope = result.at("source_scope");
    expect(scope.at("whole_project_coverage") == false && scope.at("compiler_semantics") == false &&
        scope.at("extensions").size() == 6 && scope.at("omitted_extensions") == 0, "source scope unavailable");
    auto enormous = f.options.profile;
    enormous.source_fact_roots.assign(30, std::string(4000, 'r'));
    enormous.source_fact_extensions.assign(100, ".css");
    const auto bounded = source_discovery_scope(enormous);
    expect(bounded.dump().size() < 4096 && bounded.at("omitted_roots") == 30 &&
        bounded.at("extensions").size() == 64 && bounded.at("omitted_extensions") == 36, "source scope bound");
    f.write("src/theme.css", ".changed { outline: none; }\n");
    rejected([&] { discover_source_candidates(f.options, {"focus"}); });
}

void automatic_source_checks(const fs::path& parent) {
    Fixture f(parent);
    fs::remove(f.options.root / "README.md");
    auto& profile = f.options.profile;
    profile.root_files.clear();
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    profile.source_fact_extensions.clear();
    profile.source_fact_extractors = {"language", "retool"};
    const std::string shell = "#!/bin/sh\nprintf 'Quillrotation\\n'\n";
    f.write("bin/rotate", shell);
    f.write("infra/deploy.tf", "variable \"Cedarvolumes\" { type = string }\n");
    f.write("data/lookup.sql", "SELECT Marbleledger FROM reports;\n");
    f.write("src/packed.js", "class A { run() {} } class B { run() {} }\n");
    f.write("config/batch#one", "harvest_period = 12\n");
    f.write("config/batch-one", "startup_delay = 4\n");
    const std::string exclusions = "apps/desk/metadata.json\napps/desk/nested/lib/private.sql\nignored/\n";
    f.write(".shinignore", exclusions);
    f.write("apps/desk/metadata.json", "{}\n");
    f.write("apps/desk/nested/main.rsx", "<SqlQuery id=\"Report\" query={include(\"./lib/private.sql\")} />\n");
    f.write("apps/desk/nested/lib/private.sql", "SELECT Ignoredpayload FROM archive;\n");
    const auto secret = "sk-" + std::string(64, 'Q');
    f.write("config/isolated.custom", "EagerWitness\nShellquarantine " + secret + "\nEagerConclusion\n");
    f.write("ignored/second.custom", "Unselectedquarantine " + secret + "\n");
    f.write("binary.custom", std::string("Binarywitness\0xyz", 17));
    f.publish();

    const auto doctor = inspect_generated_kb_health(f.options, true);
    expect(doctor.counts.errors == 0 && doctor.counts.warnings == 0 && doctor.counts.documents == 0 &&
           doctor.counts.redacted_files == 1 && doctor.counts.facts > 3, "automatic source-only doctor and redaction");
    const auto facts = read_file(f.options.out_root / kGeneratedDir / "facts.jsonl");
    const auto links = read_file(f.options.out_root / kGeneratedDir / "links.jsonl");
    expect(facts.find("app=apps/desk/nested") != std::string::npos &&
           facts.find("app=apps/desk ") == std::string::npos && facts.find("private.sql") == std::string::npos &&
           links.find("private.sql") == std::string::npos, "excluded Retool owners and payload bindings");

    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    RetrievalSession session(binding.generated_snapshot, false);
    SourceDiscoveryIndex reader(binding);
    const auto found = reader.query_at_snapshot(binding, {"Quillrotation", "Cedarvolumes", "Marbleledger",
        "Ignoredpayload", "Unselectedquarantine", "Binarywitness", "Shellquarantine"});
    const auto& hits = found.at("results");
    expect(hits[0].at("candidates")[0].at("path") == "bin/rotate" &&
           hits[1].at("candidates")[0].at("path") == "infra/deploy.tf" &&
           hits[2].at("candidates")[0].at("path") == "data/lookup.sql", "automatic structural and extensionless inputs");
    for (std::size_t i = 3; i < hits.size(); ++i)
        expect(hits[i].at("candidates").empty(), "excluded files and masked lines must be absent");
    const auto projected = reader.context_at_snapshot(binding, "EagerWitness").at("context");
    expect(projected.at("bodies")[0].at("path") == "config/isolated.custom" &&
           projected.dump().find("EagerConclusion") != std::string::npos &&
           projected.dump().find(secret) == std::string::npos, "eager search retains unmasked lines");
    const auto& scope = found.at("source_scope");
    expect(scope.at("selection") == "automatic-project-text" && scope.at("roots") == Json::array({"."}) &&
           scope.at("extensions").empty() && scope.at("whole_project_coverage") == false, "effective automatic scope");
    const auto query = make_command_query_request(profile, {"Marbleledger"}, 4, 2);
    const auto brief = session.brief(query);
    expect(std::any_of(brief.at("facts").begin(), brief.at("facts").end(), [](const auto& row) {
        return row.at("path") == "data/lookup.sql" && row.at("record_type") == "source-text";
    }), "Brief returns real source-only lexical evidence");
    std::set<std::string> method_ids;
    for (const auto& row : session.inspect("src/packed.js").at("records").get<std::vector<Json>>())
        if (row.at("record_type") == "ts-method" && row.at("symbol_name") == "run" &&
            row.at("start_line") == 1 && row.at("end_line") == 1)
            method_ids.insert(row.at("id").get<std::string>());
    expect(method_ids.size() == 2, "same-line declarations retain distinct syntax identities");
    const auto inspected = session.inspect("bin/rotate");
    const auto& record = inspected.at("records")[0];
    expect(record.at("record_type") == "source-text" && !record.contains("symbol_name") &&
           record.at("range_origin") == "lexical", "extensionless source has a lexical record");
    const auto request = Json{{"schema_version", "shin.source-read-request.v1"}, {"snapshot_id", session.freshness().snapshot_id},
                              {"record_ids", Json::array({record.at("id")})}}.dump();
    const auto read = session.read_selected(request);
    expect(read.at("evidence").at("bodies")[0].at("text") == shell, "bounded snapshot read of extensionless source");
    f.write(".shinignore", exclusions + "bin/rotate\n");
    rejected([&] { session.inspect("bin/rotate"); }, "project-exclusions-changed");
    rejected([&] { session.read_selected(request); }, "project-exclusions-changed");
    rejected([&] { session.brief(query); }, "project-exclusions-changed");
    rejected([&] { reader.query_at_snapshot(binding, {"Quillrotation"}); }, "project-exclusions-changed");
    rejected([&] { RetrievalSession stale(f.options, RetrievalSessionOpenMode::verified_snapshot); }, "project-exclusions-changed");

    Fixture empty(parent);
    fs::remove(empty.options.root / "README.md");
    empty.options.profile = profile;
    empty.write("unknown.data", std::string("\0\1\2", 3));
    empty.publish();
    const auto binary_only = inspect_generated_kb_health(empty.options, true);
    expect(binary_only.counts.errors > 0 && binary_only.counts.facts == 0 &&
           binary_only.counts.source_fact_candidate_files == 0, "a binary-only tree cannot qualify as searchable text");
    empty.write("changed.custom", "Initially selected text\n");
    const auto selected = enumerate_source_fact_paths(profile, empty.options.root);
    empty.write("changed.custom", std::string("\0\1\2", 3));
    rejected([&] { build_source_fact_rows(profile, empty.options.root, selected); }, "file-changed-during-verification");
}

void structure_source_checks(const fs::path& parent) {
    Fixture fixture(parent);
    auto& profile = fixture.options.profile;
    profile.automatic_project_files = true;
    profile.source_fact_roots = {"."};
    profile.source_fact_extensions.clear();
    fixture.write(".gitlab-ci.yml", "compile:\n  script: [echo compile]\ndeploy:\n  needs: [compile]\n  script: [echo deploy]\n");
    fixture.write(".buildkite/pipeline.yml", "steps:\n  - label: buildkiteWitness\n    command: echo ok\n");
    fixture.write(".env", "hiddenEnvironmentWitness=yes\n");
    fixture.write("edge/Chart.yaml", "apiVersion: v2\nname: edge\nversion: 0.1.0\n");
    fixture.write("edge/values.yaml", "rollout:\n  replicas: 3\n");
    fixture.write("edge/templates/_helpers.tpl", "{{ define \"edge.label\" }}edge{{ end }}\n");
    fixture.write("edge/templates/deploy.yaml", "name: {{ include \"edge.label\" . }}\nreplicas: {{ .Values.rollout.replicas }}\n"
        "{{ with .other }}{{ .Values.rollout.replicas }}{{ end }}\n");
    fixture.write("extra/Chart.yaml", "apiVersion: v2\nname: extra\nversion: 0.1.0\n");
    fixture.write("extra/values.yaml", "rollout:\n  replicas: 7\n");
    fixture.write("extra/templates/_helpers.tpl", "{{ define \"edge.label\" }}extra{{ end }}\n");
    fixture.write("infra/variables.tf", "variable \"region\" { type = string }\n");
    fixture.write("infra/selection.tf", "locals {\n  chosen = var.region\n  direct = instance.node\n"
        "  nested = local.hidden\n  loop = [for instance in [] : instance.node]\n}\n");
    fixture.write("infra/nested.tf", "resource \"instance\" \"node\" {\n  variable \"region\" { type = string }\n"
        "  locals { hidden = \"nested\" }\n}\n");
    fixture.write("infra/module/variables.tf", "variable \"region\" { type = string }\n");
    fixture.write("kube/config.yml", "apiVersion: v1\nkind: ConfigMap\nmetadata:\n  name: queue\n  namespace: fixtures\n");
    fixture.write("kube/other.yml", "apiVersion: v1\nkind: ConfigMap\nmetadata:\n  name: queue\n  namespace: elsewhere\n");
    fixture.write("kube/workload.yml", "apiVersion: apps/v1\nkind: Deployment\nmetadata:\n  name: demo\n  namespace: fixtures\nspec:\n"
        "  template:\n    spec:\n      containers:\n        - name: worker\n          envFrom:\n            - configMapRef:\n                name: queue\n");
    fixture.write("scripts/ops.py", "@instrument\nasync def schedule_reconcile():\n    return 2\n");
    fixture.write("Jenkinsfile", "pipeline {\n agent any\n stages { stage('Verify artifact') { steps { echo 'ok' } } }\n}\n");
    fixture.write("tools/Worker.cs", "public class Worker { public int CountJobs() => 1; }\n");
    fixture.write("ui/focus.css", ":focus-visible { outline: var(--review-ring); }\n");
    fixture.write("infra/edited.yaml", "unfinishedConfigWitness: [\n");
    fixture.publish();

    const auto graph = load_source_graph(fixture.options);
    const auto relation = [&](const char* source, const char* symbol, const char* target, int line) {
        return std::count_if(graph.links.begin(), graph.links.end(), [&](const auto& link) {
            return link.path == source && link.target == symbol && link.resolved_path == target &&
                   link.status == "resolved" && link.target_start_line == line &&
                   link.target_range_origin == "syntax-declaration";
        });
    };
    expect(relation(".gitlab-ci.yml", "compile", ".gitlab-ci.yml", 1) == 1, "GitLab YAML job dependency missing");
    expect(relation("edge/templates/deploy.yaml", "rollout.replicas", "edge/values.yaml", 2) == 1,
           "Helm value binding must stay in its chart and skip a rebound dot");
    expect(relation("edge/templates/deploy.yaml", "edge.label", "edge/templates/_helpers.tpl", 1) == 1,
           "Helm helper must resolve within the chart");
    expect(relation("infra/selection.tf", "var.region", "infra/variables.tf", 1) == 1,
           "Terraform reference must resolve to the module declaration despite nested and child module names");
    expect(relation("infra/selection.tf", "instance.node", "infra/nested.tf", 1) == 1,
           "Terraform loop variable must not create a link to a shadowed resource address");
    expect(relation("infra/selection.tf", "local.hidden", "infra/nested.tf", 3) == 0,
           "Nested HCL blocks must not define module locals");
    expect(relation("kube/workload.yml", "fixtures/queue", "kube/config.yml", 4) == 1,
           "Kubernetes ConfigMap link must honor its namespace");

    const auto facts = read_file(fixture.options.out_root / kGeneratedDir / "facts.jsonl");
    for (const auto* kind : {"python-function", "groovy-jenkins-stage", "csharp-method", "css-selector"})
        expect(facts.find(kind) != std::string::npos, "new language did not produce published syntax facts");
    expect(facts.find("yaml-key") == std::string::npos && facts.find("\"rollout.replicas\"") != std::string::npos,
           "Qualified YAML keys must be searchable without a fact row for every key");
    const auto found = discover_source_candidates(fixture.options, {
        "buildkiteWitness", "unfinishedConfigWitness", "hiddenEnvironmentWitness"
    });
    expect(found.at("results")[0].at("candidates")[0].at("path") == ".buildkite/pipeline.yml",
           "Buildkite pipeline must be selected");
    expect(found.at("results")[1].at("candidates")[0].at("range_origin") == "bounded-text-fallback",
           "unfinished config must remain searchable");
    expect(found.at("results")[2].at("candidates").empty(), "environment file must remain excluded");
}

void operation_checks(const fs::path& parent) {
    Fixture fixture(parent);
    fixture.options.profile.source_fact_extensions = {".rsx", ".java"};
    std::string widgets;
    for (int i = 0; i < 32; ++i)
        widgets += "<Text value={BudgetEditor.budgetChanges} label=\"BudgetEditor change template\" />\n";
    fixture.write("src/BudgetEditor/main.rsx", "<Frame>\n" + widgets +
        "<Event src=\"if (isValid) { await updateBudget.trigger(); }\" />\n</Frame>\n");
    fixture.write("src/BudgetEditor/actions.rsx", "<Frame>\n" + widgets +
        "<RESTQuery id=\"submitBudget\" method=\"post\" body={{ status: 'SENT_FOR_APPROVAL', changes: BudgetEditor.changes }} />\n</Frame>\n");

    std::string imports;
    for (int i = 0; i < 38; ++i)
        imports += "import sample.ShipmentBatchEventHandler" + std::to_string(i) + ";\n";
    fixture.write("src/ShipmentBatchRouter.java", "package sample;\n" + imports +
        "public class ShipmentBatchRouter {\n"
        "  void apply(Event event) {\n"
        "    if (event.is(ShipmentBatchOpenedEvent.class)) { handler.onShipmentBatchOpened(event.unpack(ShipmentBatchOpenedEvent.class)); }\n"
        "  }\n}\n");
    fixture.write("src/ShipmentBatchListener.java", "package sample;\n" + imports +
        "public class ShipmentBatchListener {\n"
        "  void onShipmentBatchOpened(ShipmentBatchOpenedEvent event) { service.onShipmentBatchOpened(event); }\n"
        "  void onShipmentBatchClosed(ExternalNotificationEvent event) { service.onShipmentBatchClosed(event); }\n"
        "}\n");
    fixture.publish();
    auto binding = fixture.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    SourceDiscoveryIndex reader(binding);
    const auto approval = reader.context_at_snapshot(binding,
        "Где BudgetEditor решает, как сохранить изменения бюджета, и что отправляется на согласование?");
    const auto dispatch = reader.context_at_snapshot(binding,
        "Where does the transport consume shipment batch events, and which handler dispatches them?");
    const auto selected_text = [](const Json& context, const std::string& path, const std::string& witness) {
        const auto& bodies = context.at("context").at("bodies");
        return std::any_of(bodies.begin(), bodies.end(), [&](const Json& row) {
            return row.at("path") == path && row.at("role") == "selected" &&
                   row.at("text").get_ref<const std::string&>().find(witness) != std::string::npos;
        });
    };
    expect(selected_text(approval, "src/BudgetEditor/main.rsx", "updateBudget.trigger()") &&
           selected_text(approval, "src/BudgetEditor/actions.rsx", "SENT_FOR_APPROVAL"),
           "approval retrieval selects the mutation call and the submitted status");
    expect(selected_text(dispatch, "src/ShipmentBatchRouter.java", "handler.onShipmentBatchOpened(") &&
           selected_text(dispatch, "src/ShipmentBatchListener.java", "service.onShipmentBatchOpened("),
           "event dispatch retrieval selects the route and the listener implementation");
}

void mixed_impact(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.options.profile.source_fact_extractors = {"language", "retool"};
    f.write("service/Store.java", "package db; public interface Store { void save(); void put(int x); void put(String s); }");
    f.write("service/Db.java", "package db; public class Db implements Store { public void save() {} }");
    f.write("service/Job.java", "package jobs; import db.Store; class Job { final Store store;\n"
        "void run() { store.save(); store.put(1); }\nvoid hidden(Object store) { store.save(); }\n"
        "void local() { Other store = create(); store.save(); } }\n");
    f.write("app/Routes.cs", "namespace Sample; partial class Routes { void Register() { Bind(); } }\n");
    f.write("app/Read.cs", "namespace Sample; partial class Routes {\n"
        "void Bind() { api.MapGet(\"/list\", List); }\nvoid List(Catalog c) { var rows = c.Rows; } }\n");
    f.write("app/Catalog.cs", "namespace Sample; class Catalog { public int Rows { get; set; } }");
    f.write("other/Routes.cs", "namespace Other; partial class Routes { void Bind() {} }");
    f.write("native/include/api.h", "int run_job(int x);\n");
    f.write("native/example/demo.c", "#include <api.h>\nint demo(void) {return run_job(3);}\n");
    f.write("native/src/abi.cpp", "#include \"api.h\"\nextern \"C\" int run_job(int x) {return x;}\n");
    f.write("native/unbound.c", "int unrelated(void) {return run_job(4);}\n");
    f.write("native/CMakeLists.txt", "add_subdirectory(src)\nadd_executable(example example/demo.c)\n"
        "target_link_libraries(example PRIVATE render)\n#target_link_libraries(example PRIVATE wrong)\n");
    f.write("native/src/CMakeLists.txt", "add_library(render STATIC abi.cpp)\n");
    f.write("project/pom.xml", "<project><groupId>dev</groupId><artifactId>parent</artifactId><version>1</version>"
        "<modules><module>api</module><module>app</module></modules></project>\n");
    const std::string common = "<project><parent><groupId>dev</groupId><artifactId>parent</artifactId><version>1</version></parent>\n";
    f.write("project/api/pom.xml", common + "<artifactId>api</artifactId></project>\n");
    f.write("project/app/pom.xml", common + "<artifactId>app</artifactId>\n<dependencies><dependency>"
        "<groupId>${project.groupId}</groupId><artifactId>api</artifactId><version>${project.version}</version></dependency>\n"
        "<dependency><groupId>dev</groupId><artifactId>api</artifactId><version>7</version></dependency>"
        "</dependencies></project>\n");
    f.write("gradle/settings.gradle.kts", "include(\":one\", \":two\")\n");
    f.write("gradle/build.gradle.kts", "project(\":one\") {\n dependencies { implementation(project(\":two\")) }\n}\n");
    f.write("apps/box/metadata.json", "{}\n");
    f.write("apps/box/main.rsx", "<App><RESTQuery id=\"StartAction\" /></App>\n");
    f.write("apps/box/lib/go.js", "const execute = (action) => action.trigger({});\nexecute(StartAction);\n"
        "const ignored = (action) => action;\nignored(StartAction);\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    const auto graph = reader_source_graph(binding);
    expect(reader_source_graph(binding) == graph, "immutable graph lifetime belongs to its snapshot");
    auto edge = [&](std::string_view from, int line, std::string_view kind, std::string_view to) {
        return std::count_if(graph->links.begin(), graph->links.end(), [&](const LinkRow& row) {
            return row.path == from && (!line || row.line == line) && row.kind == kind &&
                   row.status == "resolved" && row.resolved_path == to;
        });
    };
    expect(edge("service/Job.java", 0, "source-call", "service/Store.java") == 1 &&
           edge("service/Job.java", 2, "source-call", "service/Store.java") == 1 &&
           edge("service/Db.java", 1, "source-implements", "service/Store.java") == 1,
           "Java typed fields, ambiguous overloads, shadowing and explicit interfaces");
    expect(edge("app/Routes.cs", 1, "source-call", "app/Read.cs") == 1 &&
           edge("app/Read.cs", 2, "source-handler", "app/Read.cs") == 1 &&
           edge("app/Read.cs", 3, "source-member", "app/Catalog.cs") == 1, "partial type and handler");
    expect(edge("native/example/demo.c", 1, "source-include", "native/include/api.h") == 1 &&
           edge("native/example/demo.c", 2, "source-call", "native/src/abi.cpp") == 1 &&
           edge("native/unbound.c", 0, "source-call", "native/src/abi.cpp") == 0, "local header and C ABI");
    expect(edge("native/CMakeLists.txt", 1, "source-module", "native/src/CMakeLists.txt") == 1 &&
           edge("native/CMakeLists.txt", 3, "source-dependency", "native/src/CMakeLists.txt") == 1,
           "CMake local target");
    expect(edge("project/pom.xml", 1, "source-module", "project/api/pom.xml") == 1 &&
           edge("project/app/pom.xml", 0, "source-dependency", "project/api/pom.xml") == 1,
           "Maven local module and versioned sibling dependency");
    expect(edge("gradle/build.gradle.kts", 1, "source-module", "gradle/settings.gradle.kts") == 1 &&
           edge("gradle/build.gradle.kts", 2, "source-reference", "gradle/settings.gradle.kts") == 1,
           "Gradle configuration and dependency are distinct");
    expect(edge("apps/box/lib/go.js", 2, "source-reference", "apps/box/main.rsx") == 1 &&
           !edge("apps/box/lib/go.js", 4, "source-reference", "apps/box/main.rsx"), "Retool trigger arguments");
    RetrievalSession session(binding.generated_snapshot, true);
    expect(session.inspect("app/Read.cs", "List").at("relations").at("total") == 1,
           "same-file handler selection");
    expect(session.inspect("service/Store.java", "Store").at("relations").at("total") == 1,
           "interface implementations are not class imports");
}

void script_resolution_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("pkg/package.json", R"({"name":"shared","exports":{".":{"types":"./index.ts","default":"./index.ts"}}})");
    f.write("app/package.json", R"({"dependencies":{"shared":"workspace:*"}})");
    f.write("pkg/index.ts", "export * from './api'\n");
    f.write("pkg/api.ts", "export function beforeGap() {}\n"
        "export const typed = factory.withTypes<number>?.()\nexport function afterGap() {}\n");
    f.write("app/use.ts", "import {beforeGap, typed, afterGap} from 'shared'\nbeforeGap(); typed(); afterGap();\n");
    f.write("lib/index.ts", "export function runAction<T>() {}\n");
    f.write("lib/use.ts", "import { runAction } from '.'\nasync function run() { await runAction<number>() }\n"
        "function other(){const runAction = () => 1; runAction()}\n");
    f.write("lib/nested/index.ts", "import {runAction} from '..'\nrunAction()\n");
    f.write("other.ts", "export function runAction() {}\n");
    f.write("nested/index/index.ts", "export function runAction() {}\n");
    f.write("nested/use.ts", "import {runAction} from '.'; runAction()\n");
    f.write("competing.ts", "export function runAction() {}\nexport {runAction} from './other'\n");
    f.write("competingUse.ts", "import {runAction} from './competing'; runAction()\n");
    f.write("invalid.ts", "export function runAction(\n");
    f.write("broken.ts", "export * from './lib'\nexport * from './invalid'\n");
    f.write("incomplete.ts", "export const spare = (helper.typed<number>?.())\nexport function runAction() {}\n");
    f.write("conflict.ts", "export * from './lib'\nexport * from './incomplete'\n");
    std::string fan = "export * from './lib'\n";
    for (int i = 0; i < 70; ++i) {
        const auto leaf = "leaf" + std::to_string(i);
        f.write(leaf + ".ts", "export function " + leaf + "(){}\n");
        fan += "export * from './" + leaf + "'\n";
    }
    f.write("wide.ts", fan);
    f.write("diamond.ts", "export * from './wide'\nexport * from './lib'\n");
    f.write("late.ts", fan + "export * from './other'\n");
    f.write("loop.ts", fan + "export * from './loop'\n");
    for (const std::string name : {"wide", "diamond", "late", "loop", "conflict", "broken"})
        f.write(name + "Use.ts", "import {runAction} from './" + name + "'\nrunAction()\n");
    f.publish();
    auto graph = load_source_graph(f.options);
    const auto count = [&](const std::string& path) {
        return std::count_if(graph.links.begin(), graph.links.end(), [&](const LinkRow& row) {
            return row.path == path && row.kind == "source-call" && row.status == "resolved";
        });
    };
    expect(count("app/use.ts") == 3, "equal package branches and independent declarations around a typed optional call");
    expect(count("lib/use.ts") == 1 && count("lib/nested/index.ts") == 1,
           "directory indexes and awaited typed call outside a shadowing block");
    expect(!count("nested/use.ts") && !count("competingUse.ts"), "no nested directory guess or conflicting named export");
    expect(count("wideUse.ts") == 1 && count("diamondUse.ts") == 1, "wide unambiguous star and diamond");
    expect(!count("lateUse.ts") && !count("loopUse.ts") && !count("conflictUse.ts") && !count("brokenUse.ts"),
           "a late conflicting export, cycle or incomplete competing branch cannot prove uniqueness");
    f.write("pkg/package.json", R"({"name":"shared","exports":{".":{"types":"./index.ts","default":"./api.ts"}}})");
    f.publish();
    graph = load_source_graph(f.options);
    expect(!count("app/use.ts"), "divergent conditional exports must not be guessed");
}

void script_partial_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("helpers.ts", "export function submit() {}\n");
    f.write("actions.ts",
        "import {submit as send} from './helpers';\n"
        "export function saveItem(){send()}\n"
        "export const typed = factory.withTypes<number>?.(saveItem(), send);\n"
        "function broken(){const t = factory.withTypes<number>?.(); saveItem(); send()}\n"
        "const other = factory.withTypes<number>?.(send()); export function applyNow(){saveItem()}\n"
        "function wire(){listen(send)}\n"
        "function shadow(send: any){send()}\n"
        "function skip(){broken()}\n");
    f.write("unsafe.ts", "import {submit} from './helpers';\nfunction ok(){submit()}\n"
        "const t = factory.withTypes<number>?.();\nexport function unfinished(\n");
    f.write("duplicate.ts", "import {submit} from './helpers';\nfunction run(){submit()}\n"
        "const submit = factory.withTypes<number>?.();\n");
    f.publish();
    const auto graph = load_source_graph(f.options);
    std::multiset<std::tuple<std::string, std::string, std::string, std::string, int>> sites;
    for (const auto& row : graph.links) {
        if (row.kind != "source-call" && row.kind != "source-callback") continue;
        expect(row.status == "resolved" && row.path == "actions.ts", "unexpected partial-module site");
        sites.emplace(row.source_symbol, row.kind, row.resolved_path, row.target, row.line);
    }
    expect(sites == decltype(sites){
        {"saveItem", "source-call", "helpers.ts", "submit", 2},
        {"applyNow", "source-call", "actions.ts", "saveItem", 5},
        {"wire", "source-callback", "helpers.ts", "submit", 6}},
        "only independent bindings, calls and callbacks survive a known optional generic gap");
    std::ifstream facts(f.options.out_root / kGeneratedDir / "facts.jsonl");
    std::set<std::string> incomplete;
    for (std::string line; std::getline(facts, line);) {
        const auto fact = Json::parse(line);
        if (fact.at("record_type") == "ts-syntax-incomplete") incomplete.insert(fact.at("path").get<std::string>());
    }
    expect(incomplete == std::set<std::string>{"actions.ts", "duplicate.ts", "unsafe.ts"},
           "recovery preserves each incomplete syntax marker");
}

void script_usage_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("core.tsx",
        "export const commitItem = () => 42;\n"
        "const action = () => commitItem();\n"
        "export const Panel = () => <button onClick={commitItem}>{action()}</button>;\n"
        "export function Page() {return <Panel/>}\n"
        "export function sibling() {}\n"
        "export class Batch {}\n"
        "const local = require('./dep'); local();\n"
        "const text = 'unused'; consume(text);\n"
        "function shadow(commitItem: any) {commitItem()}\n"
        "function loop(){ for(const [commitItem] of items) commitItem(); }\n"
        "function install(){queue(() => commitItem())}\n"
        "export function recursive(){ recursive() }\n");
    f.write("use.tsx",
        "import {sibling, commitItem as save, Batch} from './core';\n"
        "import * as actions from './core';\n"
        "export function Other(){sibling()}\n"
        "export function wire(){[1].map(save); submit(actions.commitItem);}\n"
        "export const Print = () => <button onClick={save}/>;\n"
        "export const start = () => new Batch();\n"
        "export const render = () => <actions.Page/>;\n");
    f.write("twin.ts", "export function twice() {}\nfunction one(){twice()} function two(){twice()}\n");
    f.write("tile.tsx", "export function TileButton(){return <button/>}\nconst Local = () => <TileButton/>;\n");
    f.write("tile-user.tsx", "import {TileButton} from './tile';\nconst External = () => <TileButton/>;\n");
    f.write("indirect.ts", "import {wire, Other} from './use';\nexport function via(){wire(); Other()}\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    RetrievalSession session(binding.generated_snapshot, true);
    const auto report = session.inspect("core.tsx", "commitItem");
    const auto& page = report.at("relation_page");
    const auto& impact = page.at("impact");
    expect(page.at("total") == 5 && impact.at("call_sites") == 2 && impact.at("same_file_sites") == 3 &&
           impact.at("callback_arguments") == 1 && impact.at("jsx_function_props") == 2,
           "callback lines and local calls are distinct, parameters and loop bindings are excluded");
    const auto& chains = impact.at("chains");
    expect(chains.at("distinct_owners_by_hop") == Json::array({1, 1, 1}) &&
           chains.at("examples").size() == 2 && !chains.at("budget_exhausted").get<bool>() &&
           chains.at("examples")[1][0].at("symbol") == "action" &&
           chains.at("examples")[1][1].at("symbol") == "Panel" &&
           chains.at("examples")[1][2].at("symbol") == "Page" &&
           chains.at("examples")[1][2].at("kind") == "source-jsx",
           "chains join by owner, never by a sibling, function reference or nested callback");
    expect(session.inspect("core.tsx", "Batch").at("relation_page").at("impact").at("constructor_sites") == 1,
           "constructor invocation is distinct");
    expect(session.inspect("core.tsx", "recursive").at("relation_page").at("impact").at("chains")
               .at("distinct_owners_by_hop") == Json::array({0, 0, 0}), "recursion is not an indirect caller");
    expect(session.inspect("core.tsx", "local").at("relations").at("total") == 0 &&
           session.inspect("core.tsx", "text").at("relations").at("total") == 0,
           "CommonJS aliases and literal arguments are not local functions");
    const auto callers = session.inspect("core.tsx", "Panel").at("relation_page").at("impact");
    expect(callers.at("jsx_sites") == 1 && callers.at("chains").at("examples")[0][1].at("symbol") == "render",
           "JSX chain crosses a namespace import");
    std::size_t work = 1;
    const auto limited = symbol_chains(*reader_source_graph(binding), "core.tsx", "commitItem", 3, work);
    expect(limited.at("budget_exhausted") == true && work == 0, "bounded traversal is explicit");
    work = 3;
    const auto exact = symbol_chains(*reader_source_graph(binding), "core.tsx", "commitItem", 3, work);
    expect(!exact.at("budget_exhausted").get<bool>() && exact.at("edges_examined") == 3 &&
           exact.at("distinct_owners_by_hop") == Json::array({1, 1, 1}),
           "unrelated symbols and callback arguments consume no caller traversal budget");
    SourceDiscoveryIndex index(binding);
    for (auto question : {"Where is commitItem passed as a callback?", "Где передают commitItem как колбэк?"}) {
        const auto context = index.context_at_snapshot(binding, question);
        const auto& bodies = context.at("context").at("bodies");
        expect(bodies.at(0).at("function_value_sites") == 3 && bodies.at(0).at("function_value_files") == 2 &&
               !bodies.at(0).contains("call_sites"), "value usage is a separate query result");
    }
    const auto answer = index.context_at_snapshot(binding, "Who calls commitItem?");
    expect(answer.at("context").at("bodies")[0].at("call_sites") == 2,
           "named query includes local calls without counting value references");
    const auto twin = index.context_at_snapshot(binding, "Who calls twice?");
    expect(twin.at("context").at("bodies")[0].at("call_sites") == 1 &&
           session.inspect("twin.ts", "twice").at("relation_page").at("impact").at("chains")
               .at("distinct_owners_by_hop")[0] == 2, "same line retains both lexical owners");
    const auto shared = index.context_at_snapshot(binding, "Which shared UI button components are used?");
    const auto& bodies = shared.at("context").at("bodies");
    expect(bodies[0].at("jsx_reference_sites") == 1 &&
           std::none_of(bodies.begin(), bodies.end(), [](const auto& body) {
               return body.value("relation_kind", "") == "source-jsx" && body.at("path") == "tile.tsx";
           }), "broad component totals and examples exclude internal uses");
    expect(index.context_at_snapshot(binding, "Where is TileButton used?").at("context").at("bodies")[0]
               .at("jsx_reference_sites") == 2, "named JSX query includes internal uses");
    const auto missing = index.context_at_snapshot(binding, "Where is TileButton passed as a callback?");
    expect(!missing.at("context").at("bodies").at(0).contains("jsx_reference_sites") &&
           !missing.at("context").at("bodies").at(0).contains("function_value_sites"),
           "a rendered component alone does not answer a function-value question");
    expect(index.selected_context_at_snapshot(binding, "commitItem callback").dump().find("function_value_sites") ==
           std::string::npos, "no callback inference from selected-only context");
}

void script_reuse_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("leaf.ts", "export function submit() {}\n");
    f.write("barrel.ts", "export * from './leaf'\n");
    f.write("tsconfig.json", R"({"compilerOptions":{"paths":{"lib":["./barrel"]}}})");
    f.write("caller.ts", "import {submit} from 'lib';\nfunction own(){submit(); register(submit)}\nexport function view(){own()}\n");
    IncrementalSources::Files previous;
    auto refresh = [&]() {
        IncrementalSources delta([](const std::string& data) { return fnv1a64(data); });
        const bool updated = !previous.empty();
        delta.previous = std::move(previous);
        auto fast = generate_outputs(f.options.profile, f.options.root, nullptr, &delta);
        auto clean = generate_outputs(f.options.profile, f.options.root);
        expect(fast.files == clean.files, "incremental script binding differs from clean generation");
        if (updated) expect(delta.reused() >= 2, "unchanged caller syntax must be reused");
        previous = std::move(delta.next);
        f.publish();
        return load_source_graph(f.options);
    };
    auto count = [](const SourceGraph& graph) {
        return std::count_if(graph.links.begin(), graph.links.end(), [](const LinkRow& edge) {
            return edge.status == "resolved" && edge.target == "submit" && edge.path == "caller.ts";
        });
    };
    expect(count(refresh()) == 2, "function used as call and value");
    f.write("leaf.ts", "export const submit = factory()\n");
    expect(count(refresh()) == 1, "rebinding removes a callback without a function declaration");
    f.write("alt.ts", "export function submit() {}\n");
    f.write("barrel.ts", "export * from './leaf'\nexport * from './alt'\n");
    auto graph = refresh();
    expect(!count(graph) && graph.resolution_issues.at("caller.ts").contains("ambiguous-export"),
           "competing export removes the old binding");
    f.write("alt.ts", "export function submit(\n");
    graph = refresh();
    expect(!count(graph) && graph.resolution_issues.at("caller.ts").contains("partial-module"),
           "a partial competing export cannot silently prove uniqueness on refresh");
    f.write("alt.ts", "export function submit() {}\n");
    f.write("tsconfig.json", R"({"compilerOptions":{"paths":{"lib":["./alt"]}}})");
    expect(count(refresh()) == 2, "new alias resolves a prior conflict without reparsing the caller");
    f.write("caller.ts", "import {submit} from 'lib';\nconst t = factory.withTypes<number>?.(submit());\n"
        "function own(){submit(); register(submit)}\n");
    expect(count(refresh()) == 2, "an isolated grammar gap preserves independent sites on refresh");
    f.write("alt.ts", "export const submit = factory()\n");
    expect(count(refresh()) == 1, "reuse partial syntax but recheck callback targets");
    f.write("caller.ts", "import {submit} from 'lib';\nfunction own(){submit()}\nexport function unfinished(\n");
    expect(!count(refresh()), "an unrelated syntax error invalidates recovered sites");
}

void module_impact(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("package.json", R"({"workspaces":["apps/*","lib/*"]})");
    f.write("apps/a/package.json", R"({"name":"workbench"})");
    f.write("lib/actions/package.json", R"({"name":"@local/actions","exports":{"./start":"./src/init.ts"}})");
    f.write("lib/actions/src/init.ts", "export function startTask() {}\n");
    f.write("apps/a/tsconfig.json", R"({"extends":"./tsconfig.base.json"})");
    f.write("apps/a/tsconfig.base.json", R"({// local rules
        "compilerOptions":{"baseUrl":".","paths":{"ui/*":["src/*"],"deny/*":["../../../../*"]},},})");
    f.write("apps/b/tsconfig.json", R"({"compilerOptions":{"paths":{"ui/*":["kit/*"]}}})");
    f.write("apps/a/src/public/index.ts", "export { Screen as View } from '../screen';\nexport * from '../runner';\n");
    f.write("apps/a/src/runner.ts", "export function runBatch() { return 1; }\n");
    f.write("apps/a/src/screen.tsx", "export function Screen() { return <span/>; }\n");
    f.write("apps/b/kit/public.tsx", "export function View() { return <aside/>; }\n");
    f.write("apps/a/view.tsx", "import {View as Pane, runBatch as launch} from 'ui/public';\n"
        "import {startTask} from '@local/actions/start';\nexport const render = () => <Pane/>;\nlaunch();\nstartTask();\n");
    f.write("apps/b/view.tsx", "import { View } from 'ui/public';\nexport const Root = () => <View/>;\n");
    f.write("apps/a/tests/run.spec.ts", "import * as api from 'ui/public';\napi.runBatch();\napi.runBatch();\n");
    f.write("apps/a/src/utility.ts", "export function test() {}\n");
    for (int i = 0; i < 4; ++i)
        f.write("apps/a/tests/unit" + std::to_string(i) + ".ts", "import { test } from '../src/utility'; test();\n");
    f.write("apps/a/trap.ts", "import type {runBatch} from 'ui/public';\nrunBatch();\n");
    f.write("apps/a/locals.ts", "import {runBatch} from 'ui/public';\nfunction test(runBatch: any) {runBatch();}\n");
    f.write("apps/a/text.ts", "import {runBatch} from 'ui/public';\nconst text='runBatch()'; // runBatch()\nother.runBatch();\n");
    f.write("apps/a/unknown.ts", "import {runBatch} from 'deny/secret'; runBatch();\n");
    f.write("apps/a/start.ts", "import {render} from './view';\nrender();\n");
    f.write("apps/a/cycle.ts", "export * from './cycle';\nexport * from './src/runner';\n");
    f.write("apps/a/conflict.ts", "export * from './src/runner';\nexport * from './alternative';\n");
    f.write("apps/a/alternative.ts", "export function runBatch() {}\n");
    f.write("apps/a/invalid.ts", "import {runBatch} from './cycle'; runBatch();\n"
        "import {runBatch as alt} from './conflict'; alt();\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    RetrievalSession session(binding.generated_snapshot, true);
    const auto report = session.inspect("apps/a/src/runner.ts", "runBatch");
    const auto& impact = report.at("relation_page").at("impact");
    expect(impact.at("call_sites") == 3 && impact.at("direct_files") == 2 &&
           impact.at("test_or_example_files") == 1 && impact.at("indirect_files_observed") == 1 &&
           impact.at("indirect_examples")[0].at("via") == "apps/a/view.tsx" &&
           impact.at("exhaustive") == false, "direct calls and bounded indirect review");
    expect(session.inspect("lib/actions/src/init.ts", "startTask").at("relations").at("total") == 1,
           "explicit workspace export");
    expect(session.inspect("apps/a/src/screen.tsx", "Screen").at("relations").at("items")[0].at("path") == "apps/a/view.tsx" &&
           session.inspect("apps/b/kit/public.tsx", "View").at("relations").at("items")[0].at("path") == "apps/b/view.tsx",
           "each application resolves its own paths and barrels");
    expect(session.inspect("apps/a/text.ts", "absent").at("relation_page").at("impact").at("coverage") ==
           "no-indexed-sites", "zero indexed sites is not an absence guarantee");
    expect(session.inspect("README.md", "unknown").at("relation_page").at("impact").at("coverage") ==
           "symbol-analysis-unsupported", "unsupported symbol inspection is explicit");
    SourceDiscoveryIndex index(binding);
    for (const auto* question : {"Which test helpers call runBatch from apps/a/src/runner.ts?", "Which test helpers call runBatch?", "Кто вызывает runBatch?"}) {
        auto result = index.context_at_snapshot(binding, question);
        const auto& bodies = result.at("context").at("bodies");
        expect(bodies[0].at("target_symbol") == "runBatch" && bodies[0].at("caller_files") == 2 &&
               bodies[0].at("call_sites") == 3 &&
               std::count_if(bodies.begin(), bodies.end(), [](const Json& body) {
                   return body.value("range_origin", "") == "declared-reference-site" &&
                          body.value("relation_kind", "") == "source-call";
               }) == 2, "usage questions return real call lines and total");
    }
    const auto partial = index.selected_context_at_snapshot(binding, "Who calls runBatch?");
    expect(partial.dump().find("caller_files") == std::string::npos, "no caller inference from an old graph");
}

void jsx_controls(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("kit/rows.tsx", "import { Table } from 'antd';\nexport function ListTable<T>() { return <Table />; }\n"
            "export function UnusedFilter() { return <input />; }\n");
    f.write("kit/action.jsx", "export default function AddDialog() { return <button />; }\n");
    f.write("kit/fields/index.tsx", "export const SearchFilter = () => <input />;\n");
    f.write("kit/button.tsx", "const Button = () => <button />;\nexport { Button as Trigger };\n");
    f.write("buttons.tsx", "import { Trigger as Click } from './kit/button';\nconst view = <Click />;\n");
    f.write("00.test.tsx", "import { ListTable } from './kit/rows';\nconst sample = <ListTable />;\n");
    f.write("kit/demo.tsx", "export function DemoTable() { return <table />; }\n");
    f.write("00.spec.jsx", "import { DemoTable } from './kit/demo';\nconst sample = <DemoTable />;\n");
    const auto secret = "sk-" + std::string(64, 'Q');
    f.write("kit/notice.tsx", "export function NoticePanel() {\n  const key = \"" + secret +
            "\";\n  return <aside />;\n}\n");
    f.write("notice.tsx", "import { NoticePanel } from './kit/notice';\nconst view = <NoticePanel />;\n");
    f.write("one.tsx", "import { ListTable as Rows, UnusedFilter } from './kit/rows.js';\n"
            "import Action from './kit/action';\nimport * as Fields from './kit/fields';\n"
            "export const View = () => <><Rows<number> />\n<Action></Action>\n<Fields.SearchFilter /></>;\n");
    f.write("two.jsx", "import { ListTable } from './kit/rows';\nimport Other from './kit/action.jsx';\n"
            "export function OtherView() { return <><ListTable />\n<Other /></>; }\n");
    f.write("shadow.tsx", "import { ListTable } from './kit/rows';\n"
            "function Page({ListTable}: Props) { return <ListTable />; }\n");
    f.write("unused.tsx", "import type { ListTable } from './kit/rows';\n"
            "const text = '<ListTable />'; // <ListTable />\nconst Page = () => <ListTable />;\n");
    f.write("ambiguous/button.jsx", "export function TinyButton() {return <button />;}\n");
    f.write("ambiguous/button.tsx", "export function TinyButton() {return <button />;}\n");
    f.write("ambiguous/page.tsx", "import { TinyButton } from './button';\nconst page = <TinyButton />;\n");
    f.write("kit/single.tsx", "export function DialogFilterTable() { return <table />; }\n");
    f.write("single.tsx", "import { DialogFilterTable } from './kit/single';\n"
            "const page = <><DialogFilterTable />\n<DialogFilterTable />\n<DialogFilterTable /></>;\n");
    for (int i = 0; i < 12; ++i)
        f.write("style" + std::to_string(i) + ".css",
                ".ant-theme .shared-ui-components .tables .filters .forms .dialogs { color: red; }\n");
    f.write("docs/guide.md", "# Shared UI components\n\nDocumentation for reusable controls and forms.\n");
    f.publish();
    SourceDiscoveryIndex index(f.options);
    const auto shared = index.context(f.options,
        "Which shared Ant Design UI components implement table filters and dialogs across several screens?");
    const auto& ranked = shared.at("results")[0].at("candidates");
    expect(ranked.size() <= 8 && ranked.size() >= 2 &&
           ranked[0].at("jsx_consumer_files") == 2 && ranked[1].at("jsx_consumer_files") == 2 &&
           std::set<std::string>{ranked[0].at("path"), ranked[1].at("path")} ==
               std::set<std::string>{"kit/rows.tsx", "kit/action.jsx"},
           "shared component declarations must outrank styles, unused imports and repeated tags in one file");
    const auto graph = load_source_graph(f.options);
    const auto edges = [&](const std::string& path, int line, const std::string& name, const std::string& owner, int start) {
        return std::count_if(graph.links.begin(), graph.links.end(), [&](const LinkRow& link) {
            return link.path == path && link.kind == "source-jsx" && link.status == "resolved" &&
                link.line == line && link.target == name && link.resolved_path == owner &&
                link.target_start_line == start && link.target_end_line >= start;
        });
    };
    expect(edges("one.tsx", 4, "ListTable", "kit/rows.tsx", 2) == 1 &&
           edges("one.tsx", 5, "AddDialog", "kit/action.jsx", 1) == 1 &&
           edges("one.tsx", 6, "SearchFilter", "kit/fields/index.tsx", 1) == 1 &&
           edges("two.jsx", 3, "ListTable", "kit/rows.tsx", 2) == 1, "JSX aliases, generics, defaults and namespaces");
    expect(std::count_if(graph.links.begin(), graph.links.end(), [](const LinkRow& link) {
        return link.kind == "source-jsx" && link.status == "resolved";
    }) == 12, "no closing tags, type imports, shadowed or ambiguous names may count as uses");
    const auto masked = index.context(f.options, "NoticePanel");
    const auto& notice = masked.at("context").at("bodies")[0];
    expect(notice.at("range_origin") == "jsx-declaration-window" && notice.at("state") == "redacted" &&
           notice.at("redacted_line_ranges")[0].at("start_line") == 2 && masked.dump().find(secret) == std::string::npos,
           "a JSX locator must preserve the redaction marker and withhold the hidden line");
    const auto names = index.query(f.options, {"Where is Button used?", "Where is DemoTable used?",
        "shared TypeScript UI components for tables and dialogs"});
    const auto& button = names["results"][0]["candidates"][0];
    expect(button.at("target_symbol") == "Button" && button.at("jsx_consumer_files") == 1 &&
           edges("buttons.tsx", 2, "Button", "kit/button.tsx", 1) == 1, "single-word name with export and import aliases");
    expect(!names["results"][1]["candidates"][0].contains("jsx_consumer_files"), "test-only sites do not imply product use");
    expect(names["results"][2]["candidates"][0].at("jsx_consumer_files") == 2,
           "a language name in a broad question must not require a matching component");
    const auto incoming = index.context(f.options, "Where is ListTable used?");
    expect(incoming.at("context").at("bodies")[0].at("jsx_consumer_files") == 2, "test files do not count as consumers");
    expect(incoming.at("context").at("bodies")[0].at("jsx_reference_sites") == 2,
           "test-only and shadowed tags must not contribute to the usage total");
    const auto& inventories = incoming.at("context").at("relation_inventories");
    expect(std::any_of(inventories.begin(), inventories.end(), [](const Json& inventory) {
        return inventory.at("path") == "kit/rows.tsx" && inventory.at("scope") == "incoming-declared-references" &&
               inventory.at("total") == 2;
    }), "the incoming inventory and JSX usage counter must share the same site policy");
    const auto repeated = index.context(f.options, "Where is DialogFilterTable used?");
    const auto& declaration = repeated.at("context").at("bodies")[0];
    expect(declaration.at("jsx_consumer_files") == 1 && declaration.at("jsx_reference_sites") == 3,
           "uses on three lines in the same consumer are distinct sites but only one consuming file");
    expect(incoming.at("context").at("bodies")[0].at("start_line") == 2 &&
           incoming.at("context").at("bodies")[0].at("end_line") == 2 &&
           incoming.at("context").at("bodies")[0].at("text") == "export function ListTable<T>() { return <Table />; }\n",
           "the selected declaration excludes adjacent imports and unrelated definitions");
    std::set<std::string> sites;
    for (const auto& body : incoming.at("context").at("bodies"))
        if (body.value("relation_kind", "") == "source-jsx" && body.value("target_symbol", "") == "ListTable")
            sites.insert(body.at("path"));
    expect(sites == std::set<std::string>{"one.tsx", "two.jsx"}, "deliver the JSX sites, including the alias");
    const auto controls = index.query(f.options, {"Какие общие контролы таблиц и диалогов используются в разных разделах?",
        "CSS styles for shared dialog controls and tables", "Documentation for shared UI components"});
    expect(controls["results"][0]["candidates"][0]["path"].get<std::string>().starts_with("kit/"), "Russian shared UI query");
    expect(controls["results"][1]["candidates"][0]["path"].get<std::string>().ends_with(".css"), "style query stays on CSS");
    expect(controls["results"][2]["candidates"][0]["path"] == "docs/guide.md", "documentation query stays on docs");
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    SourceDiscoveryIndex reader(binding);
    const auto partial = reader.selected_context_at_snapshot(binding, "Where is ListTable used?");
    expect(partial.at("context").at("relations").empty() && partial.dump().find("jsx_consumer_files") == std::string::npos,
           "selected-only verification does not reuse graph counts from a prior generation");
}

void source_language_relation_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("pkg/worker.py", "def reconcile_queue():\n    return 1\n");
    f.write("other/worker.py", "def reconcile_queue():\n    return 2\n");
    f.write("pkg/use.py", "from .worker import reconcile_queue as run\n\ndef dispatch():\n    return run()\n");
    f.write("pkg/shadow.py", "from .worker import reconcile_queue as run\n\ndef nested(run):\n    return run()\n");
    f.write("collision/worker.py", "def reconcile_queue():\n    return 3\n");
    f.write("collision/worker/__init__.py", "def reconcile_queue():\n    return 4\n");
    f.write("collision/use.py", "from .worker import reconcile_queue as run\nrun()\n");
    f.write("native/worker.c", "int native_worker(\n    const int value\n) {\n    return value + 1;\n}\n");
    f.write("jvm/src/test/QueueTest.kt", "class QueueTest {\n    @Test\n    fun `checks status`() {\n    }\n}\n");
    f.write("jvm/settings.gradle.kts", "rootProject.name = \"sample\"\ninclude(\":core\")\n");
    f.write("jvm/app/build.gradle.kts", "dependencies {\n    implementation(project(\":core\"))\n"
        "    implementation(libs.http.client)\n}\n");
    f.write("jvm/gradle/libs.versions.toml", "[libraries]\nhttp-client = \"example:client:1\"\n");
    f.write("legacy/settings.gradle", "include ':core'\n");
    f.write("legacy/build.gradle", "dependencies {\n    implementation project(':core')\n"
        "    implementation(libs.http.client)\n}\n");
    f.write("legacy/gradle/libs.versions.toml", "[libraries]\nhttp_client = \"example:client:2\"\n");
    f.write("sql/schema.sql", "CREATE TABLE billing.jobs (id bigint PRIMARY KEY);\n"
        "CREATE VIEW billing.active AS SELECT id FROM billing.jobs;\n"
        "CREATE TABLE \"Billing\".\"Mixed\" (id bigint);\n");
    f.write("sql/archive.sql", "CREATE TABLE archive.jobs (id bigint PRIMARY KEY);\n");
    f.write("sql/query.sql", "SELECT * FROM billing.active;\n"
        "WITH jobs AS (SELECT id FROM billing.jobs) SELECT * FROM jobs;\n"
        "SELECT * FROM jobs;\nUPDATE \"Billing\".\"Mixed\" SET id = 3;\n");
    f.write("tools/verify.sh", "verify_build() { echo ok; }\n");
    f.write("app/tools/verify.sh", "verify_app() { echo ok; }\n");
    f.write(".github/workflows/verify.yml", "name: Verify\non: push\ndefaults:\n  run:\n    working-directory: app\n"
        "jobs:\n  run:\n    runs-on: ubuntu-latest\n    steps:\n      - run: |\n          bash tools/verify.sh\n"
        "      - run: bash tools/$SCRIPT.sh\n      - shell: pwsh\n        run: bash tools/verify.sh\n");
    f.write(".gitlab-ci.yml", "verify:\n  script: [sh tools/verify.sh]\n"
        "dynamic:\n  script: [cd app, sh tools/verify.sh]\n");
    f.write(".buildkite/pipeline.yml", "steps:\n  - command: ./tools/verify.sh\n");
    f.write("Dockerfile", "FROM alpine AS build\nRUN echo ok\nFROM scratch\nCOPY --from=build /out /in\n"
        "COPY --from=vendor/tools:latest /out /ext\nCOPY --from=later /out /future\nFROM alpine AS later\n");
    f.write("other/Dockerfile", "FROM alpine AS build\n");
    f.publish();

    const auto graph = load_source_graph(f.options);
    const auto edge = [&](std::string_view from, std::string_view kind, std::string_view symbol,
                          std::string_view to, int source_line, int target_line) {
        return std::count_if(graph.links.begin(), graph.links.end(), [&](const LinkRow& link) {
            return link.path == from && link.kind == kind && link.target == symbol && link.resolved_path == to &&
                link.status == "resolved" && link.line == source_line && link.target_start_line == target_line;
        });
    };
    const auto links_from = [&](std::string_view from, std::string_view kind) {
        return std::count_if(graph.links.begin(), graph.links.end(), [&](const LinkRow& link) {
            return link.path == from && link.kind == kind;
        });
    };
    expect(edge("pkg/use.py", "source-import", "reconcile_queue", "pkg/worker.py", 1, 1) == 1,
           "Python import resolves to the named declaration in its own package");
    expect(edge("pkg/use.py", "source-call", "reconcile_queue", "pkg/worker.py", 4, 1) == 1,
           "Python alias call has its own source line and kind");
    expect(edge("pkg/shadow.py", "source-import", "reconcile_queue", "pkg/worker.py", 1, 1) == 1 &&
           links_from("pkg/shadow.py", "source-call") == 0 && links_from("collision/use.py", "source-call") == 0,
           "Python shadowing and a module/package collision cannot produce a call edge");
    expect(edge("jvm/app/build.gradle.kts", "source-reference", ":core", "jvm/settings.gradle.kts", 2, 2) == 1 &&
           edge("legacy/build.gradle", "source-reference", ":core", "legacy/settings.gradle", 2, 1) == 1,
           "Kotlin and Groovy Gradle DSLs resolve module declarations in the correct build");
    expect(edge("jvm/app/build.gradle.kts", "source-reference", "libs.http.client", "jvm/gradle/libs.versions.toml", 3, 2) == 1 &&
           edge("legacy/build.gradle", "source-reference", "libs.http.client", "legacy/gradle/libs.versions.toml", 3, 2) == 1,
           "Gradle accessors follow their own build's catalog and normalize alias separators");
    expect(edge("sql/query.sql", "source-reference", "billing.active", "sql/schema.sql", 1, 2) == 1 &&
           edge("sql/query.sql", "source-reference", "billing.jobs", "sql/schema.sql", 2, 1) == 1 &&
           edge("sql/query.sql", "source-reference", "Billing.Mixed", "sql/schema.sql", 4, 3) == 1,
           "SQL references bind view, table and quoted schema declarations");
    expect(std::count_if(graph.links.begin(), graph.links.end(), [](const LinkRow& link) {
        return link.path == "sql/query.sql" && link.target == "jobs" && link.line == 3 && link.status == "ambiguous";
    }) == 1 && links_from("sql/query.sql", "source-reference") == 4,
        "SQL CTEs and ambiguous unqualified names do not invent database links");
    expect(edge(".github/workflows/verify.yml", "source-reference", "tools/verify.sh", "app/tools/verify.sh", 11, 0) == 1 &&
           links_from(".github/workflows/verify.yml", "source-reference") == 1 &&
           edge(".gitlab-ci.yml", "source-reference", "tools/verify.sh", "tools/verify.sh", 2, 0) == 1 &&
           edge(".buildkite/pipeline.yml", "source-reference", "./tools/verify.sh", "tools/verify.sh", 2, 0) == 1,
           "CI links use the literal script and correct working directory, without dynamic shell evaluation");
    expect(edge("Dockerfile", "source-reference", "build", "Dockerfile", 4, 1) == 1 &&
           links_from("Dockerfile", "source-reference") == 1,
           "Docker COPY resolves only earlier stages of the same file");

    const auto facts = read_file(f.options.out_root / kGeneratedDir / "facts.jsonl");
    for (const auto* kind : {"kotlin-test-case", "c-function", "shell-function", "dockerfile-stage"})
        expect(facts.find(kind) != std::string::npos, "structured declarations missing from published facts");
    SourceDiscoveryIndex index(f.options);
    for (const auto* query : {"Who calls reconcile_queue?", "Где вызывается reconcile_queue?"}) {
        const auto context = index.context(f.options, query).at("context");
        const auto& bodies = context.at("bodies");
        expect(std::any_of(bodies.begin(), bodies.end(), [](const Json& body) {
            return body.value("relation_kind", "") == "source-call" && body.at("path") == "pkg/use.py" &&
                   body.at("start_line") == 4 && body.at("text") == "    return run()\n";
        }), "usage query returns the exact alias call body with its relation kind");
    }
}

void large_automatic_source_checks(const fs::path& parent) {
    SourceFactPathResult tiny_files;
    tiny_files.paths.resize(8192);
    tiny_files.text_bytes = tiny_files.paths.size();
    expect(!needs_source_file_routing(tiny_files), "small files within the eager read budget use direct fragments");
    tiny_files.paths.emplace_back("last");
    expect(exceeds_eager_source_work(tiny_files), "many tiny files reuse their verified file vocabulary");
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    const std::string padding = "/*" + std::string(2 * 1024 * 1024 - 5, ' ') + "*/\n";
    for (int i = 0; i < 33; ++i) f.write("fillers/unit" + std::to_string(i) + ".js", padding);
    for (int i = 0; i < 20; ++i) f.write("parts/unit" + std::to_string(i), "Orchardcommon noun\n");
    for (int i = 0; i < 22; ++i) f.write("packages/p" + std::to_string(i) + "/vitest.config.ts",
        "const WORKSPACE_ROOT = '../..';\nexport const workspaceTest = 'file';\n");
    f.write("pnpm-workspace.yaml", "packages:\n  - 'packages/*'\n  - 'apps/*'\n");
    f.write("package.json", "{\"private\":true,\"scripts\":{\"build-package\":\"turbo run build-package\"}}\n");
    const std::string last = "first line\n" + std::string(2100, ' ') +
        "\nThe Quillmarimba identifier crosses the final archive boundary. Лимонник cr\xc3\xa8me.\n";
    f.write("zz/final", last);
    f.write("src/owners.ts", "export class Grove {\n  harvest() {}\n  plant() {}\n}\n");
    f.write("ui/rows.tsx", "export const FruitTable = () => <table />;\n");
    f.write("ui/front.tsx", "import { FruitTable as Rows } from './rows';\nconst view = <Rows />;\n");
    f.write("ui/back.jsx", "import { FruitTable } from './rows';\nconst view = <FruitTable />;\n");
    for (int i = 0; i < 20; ++i)
        f.write("theme/part" + std::to_string(i) + ".css", ".shared-ui-controls .tables { padding: 0; }\n");
    f.write("manual/guide.md", "# Documentation\n\nShared controls for entries in the orchard.\n");
    const auto secret = "sk-" + std::string(64, 'Q');
    f.write("private.custom", "RoutedWitness\nRoutedquarantine " + secret + "\nRoutedConclusion\n");
    f.publish();
    const auto routing = f.options.out_root / kSourceRoutingFile;
    expect(fs::exists(routing), "large automatic publication has a file vocabulary");
    const auto terms = read_file(routing);
    expect(terms.find("Routedquarantine") == std::string::npos && terms.find(secret) == std::string::npos,
           "masked terms never enter the file vocabulary");
    {
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(f.options);
        const auto cache = f.base / "route-cache";
        auto reader = std::make_unique<SourceDiscoveryIndex>(binding, cache);
        const auto result = reader->context_at_snapshot(binding, "Quillmarimba");
        expect(result.at("selected_source_bytes").get<std::size_t>() > kSourceIndexBytes &&
               result.at("source_bytes").get<std::size_t>() < kSourceIndexBytes &&
               result.at("refinement_source_bytes") == last.size(), "bounded file routing covers a larger source corpus");
        const auto& body = result.at("context").at("bodies")[0];
        const auto begin = body.at("byte_start").get<std::size_t>();
        const auto end = body.at("byte_end").get<std::size_t>();
        expect(result.at("results")[0].at("candidates")[0].at("path") == "zz/final" && begin > 384 &&
               end > begin && end - begin <= 1024 && body.at("text") == last.substr(begin, end - begin) &&
               body.at("text").get_ref<const std::string&>().find("Quillmarimba") != std::string::npos &&
               result.at("context").at("file_coverage").at("matching_files_complete") == true,
               "rare body-only marker in the final file returns exact verified source");
        RetrievalSession session(binding.generated_snapshot, false);
        const auto sample = session.inspect("zz/final").at("records");
        expect(sample.size() == 1 && sample[0].at("record_type") == "source-text" && sample[0].at("end_line") == 1,
               "routed Brief retains one real lexical locator");
        const auto symbols = session.inspect("src/owners.ts").at("records");
        expect(std::count_if(symbols.begin(), symbols.end(), [](const Json& row) {
            return row.at("record_type") == "ts-method";
        }) == 2, "file routing keeps every structural declaration");
        const Json read = {{"schema_version", "shin.source-read-request.v2"}, {"snapshot_id", session.freshness().snapshot_id},
                           {"file_paths", Json::array({"zz/final"})}};
        expect(session.read_selected(read.dump()).at("evidence").at("bodies")[0].at("text") == last, "large corpus exact file read");
        const auto broad = reader->context_at_snapshot(binding, "Orchardcommon").at("context");
        expect(broad.at("collection_complete") == false && broad.at("file_coverage").at("more_matching_files") == true &&
               broad.at("file_coverage").at("verified_files") == 16, "bounded broad query reports its file window");
        const auto ui = reader->context_at_snapshot(binding, "shared UI controls for tables").at("context");
        expect(ui.at("file_coverage").at("verified_files") == 16 &&
               ui.at("file_coverage").at("more_matching_files") == true &&
               ui.at("bodies")[0].at("target_symbol") == "FruitTable" &&
               ui.at("bodies")[0].at("jsx_consumer_files") == 2,
               "a JSX owner shares the file window even when styles occupy all lexical slots");
        const auto guide = reader->context_at_snapshot(binding, "documentation for shared UI controls and tables").at("context");
        expect(guide.at("file_coverage").at("verified_files") == 16 &&
               guide.at("bodies")[0].at("path") == "manual/guide.md",
               "documentation is a routing hint before subject matching in the verified fragments");
        for (const auto* query : {"Where are workspace packages declared and built from the root?",
                                  "Где объявлены пакеты workspace и как запускается сборка монорепозитория?"}) {
            const auto context = reader->context_at_snapshot(binding, query).at("context");
            const auto& returned = context.at("bodies");
            expect(context.at("file_coverage").at("verified_files") == 16 &&
                   context.at("file_coverage").at("workspace_configuration_files") == 2,
                   "workspace configuration shares the existing candidate window");
            expect(returned.size() >= 2 && std::set<std::string>{returned[0].at("path").get<std::string>(),
                   returned[1].at("path").get<std::string>()} ==
                   std::set<std::string>{"package.json", "pnpm-workspace.yaml"},
                   "verified root configurations precede repeated test configuration references");
        }
        const auto vitest = reader->context_at_snapshot(binding, "Where does Vitest configure its workspace test root?").at("context");
        expect(!vitest.at("file_coverage").contains("workspace_configuration_files") &&
               vitest.at("bodies")[0].at("path").get<std::string>().ends_with("/vitest.config.ts"),
               "a specific test configuration question keeps its source route");
        const auto projected = reader->context_at_snapshot(binding, "RoutedWitness").at("context");
        expect(projected.at("bodies")[0].at("path") == "private.custom" &&
               projected.at("bodies")[0].at("redacted_line_ranges") == Json::array({
                   {{"start_line", 2}, {"end_line", 2}, {"rules", Json::array({"openai-api-key"})},
                    {"copied_rules", Json::array()}}}) &&
               projected.dump().find("RoutedConclusion") != std::string::npos &&
               projected.dump().find(secret) == std::string::npos,
               "file-first search refines unmasked lines from a protected file");
        reader.reset();
        SourceDiscoveryIndex restored(binding, cache);
        expect(restored.context_at_snapshot(binding, "shared UI controls for tables").at("context") == ui,
               "restored file routing preserves JSX declaration and site evidence");
        expect(restored.context_at_snapshot(binding, "RoutedWitness").at("context") == projected,
               "restored file vocabulary keeps safe evidence from protected files");
        const auto again = restored.query_at_snapshot(binding, {"Quillmarimba", "Routedquarantine", "QUILLMARIMBA",
                                                                "ЛИМОННИК", "creme"});
        expect(again.at("cache").at("status") == "restored" && again.at("results")[1].at("candidates").empty() &&
               again.at("results")[0].at("candidates") == result.at("results")[0].at("candidates"),
               "file routing survives cache restore with identical locators");
        for (std::size_t i = 2; i < 5; ++i)
            expect(again.at("results")[i].at("candidates")[0].at("path") == "zz/final",
                   "routed search preserves Unicode case and accent matching");
    }
    fs::remove_all(f.options.root / "fillers");
    f.publish();
    expect(!fs::exists(routing) && !discover_source_candidates(f.options, {"Quillmarimba"}).contains("preparation_input"),
           "shrinking a project restores ordinary fragment ranking and removes the routing artifact");

    // Two neighboring physical lines cannot share a 1 KiB fallback window.
    // These files fit the byte budget and exceed the native fragment row limit.
    const std::string line = "// ordinary " + std::string(548, 'x') + "\n";
    std::string dense;
    for (int i = 0; i < 1900; ++i) dense += line;
    for (int i = 0; i < 35; ++i) f.write("fillers/dense" + std::to_string(i) + ".js", dense);
    f.publish();
    const auto row_limited = discover_source_candidates(f.options, {"Quillmarimba"});
    expect(row_limited.at("selected_source_bytes").get<std::size_t>() < kSourceIndexBytes &&
           row_limited.at("results")[0].at("candidates")[0].at("path") == "zz/final",
           "actual fragment count routes a byte-bounded project without losing its final source");
}

void compound_identifier_checks(const fs::path& parent) {
    Fixture f(parent);
    std::string summary = "// ";
    for (int i = 0; i < 14; ++i) summary += "Queued work is summarized in the dashboard at the end of each shift. ";
    f.write("src/dispatch.cpp", summary + R"(
// Shipment processing.
struct Entry { int worker_epoch; int owner_id; int parcel_id; };
bool retry(const Entry& entry, const Entry& expected) {
    return entry.worker_epoch == expected.worker_epoch &&
           entry.owner_id == expected.owner_id &&
           entry.parcel_id == expected.parcel_id;
}
)");
    for (int i = 0; i < 12; ++i)
        f.write("src/report" + std::to_string(i) + ".cpp",
                "// Retry shipment check report: worker example epoch owner example id parcel example id.\n"
                "int report() { return 0; }\n");
    f.publish();
    SourceDiscoveryIndex index(f.options);
    for (const auto* query : {
        "Where does the shipment retry check worker_epoch, owner_id, and parcel_id?",
        "Где проверяются worker_epoch, owner_id и parcel_id перед повторной отправкой?"
    }) {
        const auto result = index.context(f.options, query);
        const auto& first = result.at("context").at("bodies").at(0);
        expect(first.at("path") == "src/dispatch.cpp" &&
               first.at("text").get<std::string>().find("entry.worker_epoch == expected.worker_epoch") != std::string::npos &&
               first.at("text").get<std::string>().find("entry.parcel_id == expected.parcel_id") != std::string::npos,
               "compound identifiers locate the predicate, not a report listing the component words");
    }
}

void natural_language_checks(const fs::path& parent) {
    Fixture f(parent);
    f.write("src/retry.cpp", "// Retry failed requests after a network timeout.\nint retryRequest() { return 1; }\n");
    f.write("src/permissions.cpp", "// Validate user permissions before access to the database.\nint validatePermission() { return 2; }\n");
    f.write("src/russian.cpp", "// Проверка целостности архива\nint inspectArchive() { return 3; }\n");
    f.write("src/noise.sql", "SELECT whereClause, howValue, doesFlag, theValue, whenValue FROM words;\n");
    f.publish();
    const auto result = discover_source_candidates(f.options, {
        "Where does retrying a failed network request happen?",
        "Где повторяется запрос после таймаута сети?",
        "Где проверяются права пользователя перед доступом к базе?",
        "ПРОВЕРКА ЦЕЛОСТНОСТИ АРХИВА", "validatePermission",
        "секретарьквазипанголин", "Where does quuxPangolinNonexistent happen?"});
    const std::vector<std::string> expected = {"src/retry.cpp", "src/retry.cpp", "src/permissions.cpp",
                                              "src/russian.cpp", "src/permissions.cpp"};
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const auto& candidates = result.at("results")[i].at("candidates");
        expect(!candidates.empty() && candidates[0].at("path") == expected[i],
               ("natural language owner: " + std::to_string(i)).c_str());
    }
    for (std::size_t i : {5, 6})
        expect(result.at("results")[i].at("candidates").empty(), "no stop-word-only or invented language evidence");
    const auto forms = discover_source_candidates(f.options, {"validate permission", "validating validated permission permissions"});
    expect(forms.at("results")[0].at("candidates") == forms.at("results")[1].at("candidates"),
           "equivalent inflections must not multiply BM25 weight");

    Fixture breadth(parent);
    std::string repeated;
    for (int i = 0; i < 200; ++i) repeated += "SELECT retry, request, network, timeout FROM values_table;\n";
    for (int i = 0; i < 8; ++i) breadth.write("src/part" + std::to_string(i) + ".sql", repeated);
    breadth.publish();
    auto diverse = discover_source_candidates(breadth.options, {"retry request network timeout", "retry", "состояние"});
    const auto& broad = diverse.at("results")[0];
    expect(broad.at("distinct_paths_first") == true && broad.at("candidates").size() == 8, "broad query keeps the span cap");
    std::set<std::string> paths;
    for (const auto& candidate : broad.at("candidates")) paths.insert(candidate.at("path"));
    expect(paths.size() == 8, "different files precede duplicate spans for broad discovery");
    expect(diverse.at("results")[1].at("distinct_paths_first") == false &&
           diverse.at("results")[1].at("candidates")[0].at("path") == diverse.at("results")[1].at("candidates")[1].at("path"),
           "short symbol queries preserve BM25 span order");
    expect(diverse.at("results")[2].at("distinct_paths_first") == false, "translation hints cannot trigger broad-query diversity");
    for (int i = 2; i < 8; ++i) fs::remove(breadth.options.root / ("src/part" + std::to_string(i) + ".sql"));
    breadth.publish();
    diverse = discover_source_candidates(breadth.options, {"retry request network timeout"});
    const auto& filled = diverse.at("results")[0].at("candidates");
    expect(filled.size() == 4 && filled[0].at("path") != filled[1].at("path") && filled[0].at("path") == filled[2].at("path"),
           "second spans fill spare capacity without exceeding two per file");
}

void resident_checks(const fs::path& parent) {
    Fixture f(parent);
    f.write("src/live.sql", "SELECT stableResidentNeedle;\n");
    f.publish();
    SourceDiscoveryIndex index(f.options);
    const auto cold = discover_source_candidates(f.options, {"stableResidentNeedle"});
    const auto first = index.query(f.options, {"stableResidentNeedle"});
    const auto second = index.query(f.options, {"stableResidentNeedle"});
    expect(first.at("results")[0].at("candidates") == cold.at("results")[0].at("candidates") &&
           first.at("results")[0].at("candidates") == second.at("results")[0].at("candidates"), "cold and reused parity");
    expect(first.at("reuse").at("query_sequence") == 1 && second.at("reuse").at("query_sequence") == 2 &&
           second.at("reuse").at("reused") == true && second.at("preparation_ms") == 0 &&
           second.at("reuse").at("index_builds") == 1, "no hidden rebuild on reuse");
    auto wrong = f.options;
    wrong.root = f.base / "another-project";
    rejected([&] { index.query(wrong, {"stableResidentNeedle"}); }, "source-discovery-binding-mismatch");
    wrong = f.options;
    wrong.out_root = f.base / "another-index";
    rejected([&] { index.query(wrong, {"stableResidentNeedle"}); }, "source-discovery-binding-mismatch");
    wrong = f.options;
    wrong.profile.config_hash = "changed-policy";
    rejected([&] { index.query(wrong, {"stableResidentNeedle"}); }, "source-discovery-binding-mismatch");
    rejected([&] { index.query(f.options, {}); }, "source-discovery-query-limit");
    std::string vocabulary;
    for (unsigned i = 0; i < 64; ++i) vocabulary += " термин" + std::to_string(i);
    validate_source_discovery_query_budget(vocabulary);
    vocabulary += " термин64";
    rejected([&] { validate_source_discovery_query_budget(vocabulary); }, "source-discovery-token-limit");
    rejected([&] { index.query(f.options, {vocabulary}); }, "source-discovery-token-limit");
    auto missing_output = f.options;
    missing_output.out_root /= "absent";
    rejected([&] { discover_source_candidates(missing_output, {vocabulary}); }, "source-discovery-token-limit");
    expect(index.query(f.options, {"stableResidentNeedle"}).at("reuse").at("query_sequence") == 3,
           "bad requests do not invalidate good index");

    std::latch start(8);
    std::vector<std::future<bool>> callers;
    callers.reserve(8);
    for (int i = 0; i < 8; ++i) callers.push_back(std::async(std::launch::async, [&] {
        start.arrive_and_wait();
        try {
            const auto result = index.query(f.options, {"stableResidentNeedle"});
            expect(result.at("results")[0].at("candidates") == first.at("results")[0].at("candidates"), "concurrent parity");
            return true;
        } catch (const CliError& error) {
            expect(error.code() == "source-discovery-busy", "concurrent calls either succeed or fail busy");
            return false;
        }
    }));
    int successes = 0;
    for (auto& caller : callers) successes += caller.get();
    expect(successes > 0, "at least one concurrent request completes");

    f.write("src/live.sql", "SELECT replacedResidentNeedle;\n");
    rejected([&] { index.query(f.options, {"stableResidentNeedle"}); });
    f.write("src/live.sql", "SELECT stableResidentNeedle;\n");
    rejected([&] { index.query(f.options, {"stableResidentNeedle"}); }, "source-discovery-invalidated");
    SourceDiscoveryIndex restored(f.options);
    expect(restored.query(f.options, {"stableResidentNeedle"}).at("ok") == true, "explicit reprepare restores service");
    f.write("src/live.sql", "SELECT newGenerationNeedle;\n");
    f.publish(); // Must not wait on an idle resident object's publication lock.
    rejected([&] { restored.query(f.options, {"stableResidentNeedle"}); }, "source-discovery-snapshot-changed");
    SourceDiscoveryIndex updated(f.options);
    expect(updated.query(f.options, {"newGenerationNeedle"}).at("results")[0].at("candidates").size() == 1,
           "new generation is selected only by explicit preparation");

    Fixture policy(parent);
    policy.write("src/live.sql", "SELECT profileDriftNeedle;\n");
    const auto config = policy.base / "profile.json";
    { std::ofstream stream(config); stream << "{\"policy\":1}"; }
    policy.options.profile.config_source = config.generic_string();
    policy.options.profile.config_hash = fnv1a64(read_file(config));
    policy.publish();
    SourceDiscoveryIndex policy_index(policy.options);
    { std::ofstream stream(config); stream << "{\"policy\":2}"; }
    rejected([&] { policy_index.query(policy.options, {"profileDriftNeedle"}); });
    { std::ofstream stream(config); stream << "{\"policy\":1}"; }
    rejected([&] { policy_index.query(policy.options, {"profileDriftNeedle"}); }, "source-discovery-invalidated");
}

void snapshot_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".ts"};
    const std::string owner = "import { checked } from './payload';\nexport const selectedSnapshotNeedle = checked();\n";
    f.write("src/owner.ts", owner);
    f.write("src/payload.ts", "export const checked = () => 42;\n");
    f.write("src/unrelated.ts", "export const unrelated = 1;\n");
    f.publish();
    const auto snapshot = GeneratedSnapshot::load(f.options);
    auto binding = f.options;
    binding.generated_snapshot = snapshot;
    const auto cache = fs::absolute(f.base / "snapshot-cache");
    {
        SourceDiscoveryIndex disk(f.options);
        rejected([&] { disk.query_at_snapshot(binding, {"selectedSnapshotNeedle"}); },
                 "source-discovery-binding-mismatch");
        rejected([&] { disk.context_at_snapshot(binding, "selectedSnapshotNeedle"); },
                 "source-discovery-binding-mismatch");
    }
    Json baseline;
    {
        SourceDiscoveryIndex cold(binding, cache);
        baseline = cold.query_at_snapshot(binding, {"selectedSnapshotNeedle"});
        expect(baseline.at("cache").at("status") == "created", "snapshot source cache created");
        auto other = binding;
        other.generated_snapshot = GeneratedSnapshot::load(f.options);
        rejected([&] { cold.query_at_snapshot(other, {"selectedSnapshotNeedle"}); },
                 "source-discovery-binding-mismatch");
        rejected([&] { cold.context_at_snapshot(other, "selectedSnapshotNeedle"); },
                 "source-discovery-binding-mismatch");
        rejected([&] { cold.query_at_snapshot(f.options, {"selectedSnapshotNeedle"}); },
                 "source-discovery-binding-mismatch");
        rejected([&] { cold.context_at_snapshot(f.options, "selectedSnapshotNeedle"); },
                 "source-discovery-binding-mismatch");
        other = binding;
        other.root = fs::absolute(f.base / "other-project");
        rejected([&] { SourceDiscoveryIndex wrong(other); }, "source-discovery-binding-mismatch");
        f.write("src/owner.ts", owner + "// outside selected chunk\n");
        rejected([&] { cold.query_at_snapshot(binding, {"selectedSnapshotNeedle"}); }, "source-read-hash-mismatch");
        f.write("src/owner.ts", owner);
        expect(cold.query(binding, {"selectedSnapshotNeedle"}).at("index_freshness").at("current") == true,
               "regular snapshot-backed query still assesses global currentness");
    }
    SourceDiscoveryIndex warm(binding, cache);
    const auto restored = warm.query_at_snapshot(binding, {"selectedSnapshotNeedle"});
    expect(restored.at("cache").at("status") == "restored" && restored.at("reuse").at("index_builds") == 0,
           "snapshot source cache restored without rebuilding");
    f.write("src/unrelated.ts", "export const replacedUnrelated = 2;\n");
    f.write("src/added.ts", "export const added = 3;\n");
    const auto count = generation_execution_count();
    const auto query = warm.query_at_snapshot(binding, {"selectedSnapshotNeedle"});
    expect(query.at("results")[0].at("candidates") == baseline.at("results")[0].at("candidates") &&
           query.at("reuse").at("reused") == true && query.at("preparation_ms") == 0,
           "snapshot query reuses resident source cache despite unrelated changes");
    const auto& freshness = query.at("index_freshness");
    expect(freshness.at("status") == "not-assessed" && freshness.at("current") == false &&
           freshness.at("fully_verified") == false && query.at("snapshot_id") == snapshot->id(),
           "snapshot discovery does not claim global freshness");
    expect(generation_execution_count() == count, "snapshot query does not regenerate the corpus");
    rejected([&] { SourceDiscoveryIndex stale(binding, cache); });
    const auto context = warm.context_at_snapshot(binding, "selectedSnapshotNeedle");
    expect(context.at("context").at("bodies").size() == 2 &&
           context.at("context").at("bodies")[0].at("text") == owner &&
           context.at("index_freshness").at("status") == "not-assessed",
           "snapshot context materializes selected and declared related sources only");
    f.write("src/payload.ts", "export const checked = () => 43;\n");
    expect(warm.query_at_snapshot(binding, {"selectedSnapshotNeedle"}).at("ok") == true,
           "metadata query does not traverse unreturned related bodies");
    rejected([&] { warm.context_at_snapshot(binding, "selectedSnapshotNeedle"); }, "source-read-hash-mismatch");
    f.write("src/payload.ts", "export const checked = () => 42;\n");
    f.write("src/owner.ts", owner + "// stale selected source\n");
    rejected([&] { warm.query_at_snapshot(binding, {"selectedSnapshotNeedle"}); }, "source-read-hash-mismatch");
    rejected([&] { warm.context_at_snapshot(binding, "selectedSnapshotNeedle"); }, "source-read-hash-mismatch");
    f.write("src/owner.ts", owner);
    rejected([&] { warm.query(binding, {"selectedSnapshotNeedle"}); });
    rejected([&] { warm.query_at_snapshot(binding, {"selectedSnapshotNeedle"}); }, "source-discovery-invalidated");
    rejected([&] { warm.context(binding, "selectedSnapshotNeedle"); }, "source-discovery-invalidated");
}

void context_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".ts", ".tsx"};
    f.write("src/owner.ts", "import { checked } from './payload';\nexport const navigationNeedle = checked();\n");
    f.write("src/payload.ts", "export const checked = () => 42;\n");
    f.publish();
    SourceDiscoveryIndex index(f.options);
    const auto found = index.query(f.options, {"navigationNeedle"});
    const auto result = index.context(f.options, "navigationNeedle");
    expect(result.at("schema_version") == "shin.source-context.v1", "context schema");
    expect(result.at("results")[0].at("candidates") == found.at("results")[0].at("candidates"), "collection never reranks");
    const auto& context = result.at("context");
    expect(context.at("answer_complete") == false && context.at("collection_complete") == true, "bounded collection not answer proof");
    expect(context.at("bodies").size() == 2 && context.at("relations").size() == 1, "one-hop source delivery");
    expect(context.at("bodies")[0].at("text") == read_file(f.options.root / "src/owner.ts"), "selected raw bytes");
    expect(context.at("bodies")[1].at("text") == "export const checked = () => 42;\n" &&
           context.at("bodies")[1].at("role") == "related", "linked exact body");
    expect(index.context(f.options, "opaqueAbsentUniqueMarker").at("context").at("bodies").empty(), "empty query does not collect arbitrary context");
    expect(index.context(f.options, "opaqueAbsentUniqueMarker").at("context").at("collection_complete") == false, "empty is not complete evidence");
    const auto cache = fs::absolute(f.base / "cache");
    { SourceDiscoveryIndex cold(f.options, cache); (void)cold.context(f.options, "navigationNeedle"); }
    { SourceDiscoveryIndex warm(f.options, cache);
      expect(warm.context(f.options, "navigationNeedle").at("context") == context, "restored context parity"); }
    f.write("src/payload.ts", "export const checked = () => 43;\n");
    rejected([&] { index.context(f.options, "navigationNeedle"); });

    Fixture withheld(parent);
    withheld.options.profile.source_fact_extensions = {".ts", ".tsx"};
    withheld.write("src/owner.ts", "import { secret } from './secret';\nimport { large } from './large';\n"
                                   "import { route } from './dual';\nexport const guardedContextNeedle = 1;\n");
    const std::string secret = "sk-" + std::string(64, 'Q');
    withheld.write("src/secret.ts", "export const secret = \"" + secret + "\"; // gitleaks:allow\n");
    withheld.write("src/large.ts", "export const large = 1;\n/*" + std::string(5000, 'a') + "*/\n");
    withheld.write("src/dual.ts", "export const route = 1;\n");
    withheld.write("src/dual.tsx", "export const route = 2;\n");
    withheld.publish();
    SourceDiscoveryIndex guarded(withheld.options);
    const auto incomplete = guarded.context(withheld.options, "guardedContextNeedle");
    expect(incomplete.dump().find(secret) == std::string::npos, "linked secret suppression cannot opt out");
    expect(incomplete.at("context").at("bodies").size() == 1, "no secret large or ambiguous linked body");
    expect(incomplete.at("context").at("collection_complete") == false, "omissions are not hidden");
    std::set<std::string> reasons;
    for (const auto& row : incomplete.at("context").at("omissions")) reasons.insert(row.at("reason"));
    expect(reasons == std::set<std::string>{"redacted", "related-file-too-large"}, "specific omission reasons");
    for (const auto& edge : incomplete.at("context").at("relations"))
        expect(edge.at("target_path") != "src/dual.ts" && edge.at("target_path") != "src/dual.tsx", "no invented ambiguous link");

    Fixture late(parent);
    late.options.profile.source_fact_extensions = {".ts"};
    std::string owner;
    for (int i = 0; i < 24; ++i) owner += "import { earlier" + std::to_string(i) + " } from './early';\n";
    const auto begin = owner.size();
    owner += "import { producer } from './producer';\n";
    late.write("src/owner.ts", owner);
    late.write("src/early.ts", "export const early = 0;\n");
    const std::string producer = "export const producer = 1;\nexport const requiredTail = 2;\n";
    late.write("src/producer.ts", producer);
    late.publish();
    const auto candidate = [](const std::string& path, const std::string& text, std::size_t first, std::size_t last) {
        return Json{{"path", path}, {"byte_start", first}, {"byte_end", last},
            {"source_content_hash", fnv1a64(text)}, {"span_hash", fnv1a64(text.substr(first, last - first))},
            {"start_line", 1 + std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(first), '\n')},
            {"end_line", 1 + std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(last - 1), '\n')}};
    };
    RetrievalSession session(late.options, RetrievalSessionOpenMode::verified_snapshot);
    const auto late_context = collect_source_context(late.options, session.freshness().snapshot_id,
        Json::array({candidate("src/owner.ts", owner, begin, owner.size()),
                     candidate("src/producer.ts", producer, 0, producer.find('\n') + 1)}),
        {{"src/owner.ts", fnv1a64(owner)}, {"src/producer.ts", fnv1a64(producer)}});
    expect(late_context.at("relations").size() == 1 &&
           late_context.at("relations")[0].at("target_path") == "src/producer.ts", "filter range before link cap");
    expect(late_context.at("bodies").size() == 3 && late_context.at("bodies")[2].at("text") == producer,
           "selected fragment does not suppress complete dependency");
    expect(late_context.at("bodies")[2].at("source_line") == 25 &&
           late_context.at("bodies")[2].at("source_path") == "src/owner.ts", "dependency retains consumer coordinates");
    expect(late_context.at("collection_complete") == true, "unselected early links do not consume the task budget");

    Fixture imports(parent);
    imports.options.profile.source_fact_extensions = {".ts"};
    const std::string caller = "import './setup';\nimport { openChannel, closeChannel, loadArchive, readChannel } from './channels';\n"
                               "export const start = () => openChannel();\n";
    const std::string prefix = "/*" + std::string(5000, 'p') + "*/\r\n";
    const std::string open = "export async function openChannel() {\r\n  return transport.connect();\r\n}\r\n";
    const std::string channels = prefix + open + "export function closeChannel() {}\n"
        "export function openHiddenChannel() {}\n"
        "export function loadArchive() { /*" + std::string(4096, 'a') + "*/ }\n"
        "export function readChannel() {\n  const token = \"" + secret + "\";\n  return channel.read();\n}\n";
    const std::string setup = "export const initialized = true;\n";
    imports.write("src/start.ts", caller);
    imports.write("src/setup.ts", setup);
    imports.write("src/channels.ts", channels);
    imports.publish();
    RetrievalSession import_session(imports.options, RetrievalSessionOpenMode::verified_snapshot);
    const auto collect_import = [&](std::string_view question, SourceContextScope scope = SourceContextScope::with_relations) {
        return collect_source_context(imports.options, import_session.freshness().snapshot_id,
            Json::array({candidate("src/start.ts", caller, 0, caller.size())}),
            {{"src/start.ts", fnv1a64(caller)}, {"src/setup.ts", fnv1a64(setup)}, {"src/channels.ts", fnv1a64(channels)}},
            std::nullopt, question, scope);
    };
    const auto verified = collect_import("How does openChannel connect?", SourceContextScope::selected);
    const auto& definition = verified.at("bodies").at(0);
    expect(verified.at("bodies").size() == 2 && definition.at("text") == open && definition.at("role") == "selected" &&
           definition.at("range_origin") == "query-matched-declaration" && !definition.contains("source_path") &&
           !definition.contains("relation_kind") && verified.at("relations").empty() &&
           verified.at("relation_inventories").empty() && verified.at("collection_complete") == false,
           "a verified declaration must not claim a current dependency edge during refresh");
    expect(collect_import("openChannel closeChannel", SourceContextScope::selected).at("bodies").size() == 1,
           "ambiguous declaration escaped direct-only selection");
    const auto hidden = collect_import("readChannel", SourceContextScope::selected);
    expect(hidden.dump().find(secret) == std::string::npos && hidden.at("bodies")[0].at("state") == "redacted",
           "a directly matched declaration must still apply source redaction");
    const auto match = collect_import("How does openChannel connect?");
    const auto& picked = match.at("bodies").at(1);
    expect(picked.at("range_origin") == "query-matched-declaration" && picked.at("target_symbol") == "openChannel" &&
           picked.at("text") == open && picked.at("start_line") == 2 && picked.at("end_line") == 4 &&
           picked.at("byte_start") == prefix.size() && picked.at("byte_end") == prefix.size() + open.size() &&
           picked.at("span_hash") == fnv1a64(open) && picked.at("source_content_hash") == fnv1a64(channels),
           "a unique named declaration precedes unrelated imports and preserves exact source bytes");
    expect(picked.at("source_line") == 2 && picked.at("relation_kind") == "source-import" &&
           !match.at("relations").at(1).contains("target_symbol") && match.at("bodies").size() == 3,
           "matching a declaration does not invent a resolved symbol edge or duplicate export facts");
    for (const auto* question : {"openChannelExtra", "reopenChannel", "openHiddenChannel", "openChannel closeChannel"}) {
        const auto skipped = collect_import(question);
        expect(skipped.at("bodies").size() == 2 && skipped.at("omissions").at(0).at("reason") == "related-file-too-large",
               "partial names, unrelated symbols and ambiguous matches cannot select a declaration");
    }
    const auto large = collect_import("loadArchive");
    const auto& missing_range = large.at("omissions").at(0);
    expect(missing_range.at("reason") == "related-range-too-large" && missing_range.at("target_symbol") == "loadArchive" &&
           missing_range.at("start_line") == 7 && missing_range.at("end_line") == 7,
           "an oversized declaration retains a precise follow-up address");
    const auto masked = collect_import("readChannel");
    const auto& safe = masked.at("bodies").at(1);
    expect(masked.dump().find(secret) == std::string::npos && masked.at("collection_complete") == false &&
           safe.at("state") == "redacted" && safe.at("redacted_line_ranges").at(0).at("start_line") == 9 &&
           safe.at("text").get_ref<const std::string&>().find("return channel.read()") != std::string::npos,
           "a recovered definition preserves the scanner's line markers and safe text");
    imports.write("src/channels.ts", channels + "// changed outside the declaration\n");
    rejected([&] { collect_import("openChannel"); }, "source-read-hash-mismatch");

    Fixture budget(parent);
    budget.options.profile.source_fact_extensions = {".ts"};
    Json crowded = Json::array();
    std::map<std::string, std::string> budget_sources;
    for (int i = 0; i < 8; ++i) {
        const auto path = "src/unit" + std::to_string(i) + ".ts";
        const auto content = std::string(i == 0 ? "import './dependency';\n" : "") + "//" + std::string(970, '\\') + "\n";
        budget.write(path, content);
        budget_sources[path] = fnv1a64(content);
        crowded.push_back(candidate(path, content, 0, content.size()));
    }
    const auto dependency = "export const dependency = '" + std::string(3000, 'x') + "';\n";
    budget.write("src/dependency.ts", dependency);
    budget_sources["src/dependency.ts"] = fnv1a64(dependency);
    budget.publish();
    RetrievalSession budget_session(budget.options, RetrievalSessionOpenMode::verified_snapshot);
    const auto limited = collect_source_context(budget.options, budget_session.freshness().snapshot_id, crowded, budget_sources);
    const auto missing = std::find_if(limited.at("omissions").begin(), limited.at("omissions").end(), [](const Json& row) {
        return row.at("path") == "src/dependency.ts";
    });
    expect(missing != limited.at("omissions").end() && missing->at("reason") == "serialized-body-budget",
           "independent TypeScript fixture reproduces body budget omission");
    expect(missing->at("start_line") == 1 && missing->at("end_line") == 1 && missing->contains("target_symbol") &&
           !missing->contains("text"), "omission keeps target address without rejected body");

    Fixture declarations(parent);
    declarations.options.profile.source_fact_roots = {"apps"};
    declarations.options.profile.source_fact_extensions = {".rsx"};
    declarations.options.profile.source_fact_extractors = {"retool"};
    const std::string file = "apps/admin/Example/functions.rsx";
    std::string definitions = "<GlobalFunctions>\n<State id=\"Consumer\" value=\"{{ First.data + Second.data }}\" />\n";
    const auto selected_end = definitions.size();
    definitions += "<!--" + std::string(5000, 'p') + "-->\n";
    const std::string first = "<RESTQuery id=\"First\"\n query=\"/first\" body=\"{{ requestPayload }}\" />\n";
    const std::string second = "<RESTQuery id=\"Second\" query=\"/second\" />\n";
    definitions += first + second + "</GlobalFunctions>\n";
    declarations.write(file, definitions);
    declarations.publish();
    RetrievalSession declaration_session(declarations.options, RetrievalSessionOpenMode::verified_snapshot);
    const auto declared = collect_source_context(declarations.options, declaration_session.freshness().snapshot_id,
        Json::array({candidate(file, definitions, 0, selected_end)}), {{file, fnv1a64(definitions)}});
    expect(declared.at("bodies").size() == 3 && declared.at("bodies")[1].at("text") == first &&
           declared.at("bodies")[2].at("text") == second, "distinct same-file targets survive path deduplication");
    expect(declared.at("bodies")[1].at("range_origin") == "rsx-opening-tag" &&
           declared.at("bodies")[1].at("byte_start").get<std::size_t>() > 4096 &&
           declared.at("collection_complete") == true, "bounded declaration from an oversized file");
    const Json legacy = {{"path", file}, {"line", 2}, {"kind", "source-reference"}, {"target", "First"},
        {"resolved_path", file}, {"status", "resolved"}, {"text", "First"}};
    expect(parse_link_row(legacy.dump()).target_start_line == 0, "old graph rows have no invented target range");

    auto valid = legacy;
    valid.update({{"target_start_line", 4}, {"target_end_line", 5}, {"target_range_origin", "rsx-opening-tag"}});
    expect(parse_link_row(valid.dump()).target_end_line == 5, "target range round trip");
    for (const auto& invalid : Json::array({Json{{"target_end_line", 0}}, Json{{"target_start_line", "4"}},
        Json{{"target_start_line", nullptr}}, Json{{"target_range_origin", "guessed"}}, Json{{"status", "ambiguous"}}})) {
        auto corrupt = valid;
        corrupt.update(invalid);
        rejected([&] { (void)parse_link_row(corrupt.dump()); }, "index-corrupt");
    }

    Fixture java(parent);
    java.options.profile.source_fact_extensions = {".java"};
    const std::string consumer = "import types.Needed;\nclass Consumer {}\n";
    const std::string needed = "public class Needed { public int value() { return 7; } }\n";
    const std::string package = "package types;\n";
    const std::string types = package + needed + "/*" + std::string(5000, 'p') + "*/\nclass OtherType {}\n";
    java.write("src/Consumer.java", consumer);
    java.write("src/Needed.java", types);
    java.write("src/OtherConsumer.java", "import types.OtherType;\nclass OtherConsumer {}\n");
    java.publish();
    RetrievalSession java_session(java.options, RetrievalSessionOpenMode::verified_snapshot);
    const auto java_context = collect_source_context(java.options, java_session.freshness().snapshot_id,
        Json::array({candidate("src/Consumer.java", consumer, 0, consumer.size())}),
        {{"src/Consumer.java", fnv1a64(consumer)}, {"src/Needed.java", fnv1a64(types)}});
    expect(java_context.at("bodies").size() == 2 && java_context.at("bodies")[1].at("text") == needed &&
           java_context.at("bodies")[1].at("range_origin") == "syntax-declaration", "same collector reads Java AST declaration ranges");
    SourceDiscoveryIndex usage_index(java.options);
    for (const auto* query : {"Who uses the Needed type?", "Кто использует класс Needed?"}) {
        const auto result = usage_index.context(java.options, query);
        const auto& links = result.at("context").at("relations");
        expect(std::any_of(links.begin(), links.end(), [](const Json& edge) {
            return edge.at("direction") == "incoming" && edge.at("path") == "src/Consumer.java" &&
                   edge.at("source_line") == 1 && edge.at("target_path") == "src/Needed.java";
        }), "usage query includes the verified import site");
    }
    const auto usage_context = collect_source_context(java.options, java_session.freshness().snapshot_id,
        Json::array({candidate("src/Needed.java", types, package.size(), package.size() + needed.size())}),
        {{"src/Needed.java", fnv1a64(types)}, {"src/Consumer.java", fnv1a64(consumer)}}, std::vector<std::string>{});
    const auto& use = usage_context.at("bodies").at(1);
    expect(usage_context.at("relations").size() == 1 && use.at("path") == "src/Consumer.java" &&
           use.at("range_origin") == "declared-reference-site" && use.at("start_line") == 1 &&
           use.at("text") == "import types.Needed;\n", "incoming ranges exclude unrelated declarations in the same file");
}

void disk_checks(const fs::path& parent) {
    Fixture f(parent);
    f.write("src/live.sql", "SELECT persistentNeedle;\n");
    f.publish();
    const auto cache = fs::absolute(f.base / "cache");
    const auto baseline = discover_source_candidates(f.options, {"persistentNeedle"});
    {
        SourceDiscoveryIndex first(f.options, cache);
        const auto result = first.query(f.options, {"persistentNeedle"});
        expect(result.at("cache").at("status") == "created", "first cache creation");
        expect(result.at("results")[0].at("candidates") == baseline.at("results")[0].at("candidates"), "disk cold parity");
    }
    fs::path database;
    for (const auto& file : fs::directory_iterator(cache))
        if (file.path().extension() == ".sqlite") database = file.path();
    expect(!database.empty(), "SQLite artifact exists");
    const auto before = read_file(database);
    expect(before.starts_with("SQLite format 3"), "native SQLite artifact");
    {
        SourceDiscoveryIndex reopened(f.options, cache);
        const auto result = reopened.query(f.options, {"persistentNeedle"});
        expect(result.at("cache").at("status") == "restored", "restart restores index");
        expect(result.at("reuse").at("index_builds") == 0, "restoration does not claim a source rebuild");
        expect(result.at("results")[0].at("candidates") == baseline.at("results")[0].at("candidates"), "restored parity");
        expect(read_file(database) == before, "queries never persist query text");
    }
    {
        SourceCache old_format(cache, database.stem().string());
        const auto saved = old_format.load();
        if (!saved) throw std::runtime_error("expected cache artifact");
        auto bytes = *saved;
        const auto format = bytes.find(SourceCache::format);
        expect(format != std::string::npos, "cache format is bound");
        bytes.replace(format, std::string_view(SourceCache::format).size(), "shin.source-cache.v3");
        old_format.save(bytes);
    }
    {
        SourceDiscoveryIndex upgraded(f.options, cache);
        expect(upgraded.query(f.options, {"persistentNeedle"}).at("cache").at("status") == "rebuilt",
               "old projection cache is never reused");
    }
    { std::ofstream corrupt(database, std::ios::trunc); corrupt << "interrupted artifact"; }
    {
        SourceDiscoveryIndex repaired(f.options, cache);
        expect(repaired.query(f.options, {"persistentNeedle"}).at("cache").at("status") == "rebuilt", "corruption rebuilds");
    }
#ifndef _WIN32
    {
        SourceCache slot(cache, database.stem().string());
        rejected([&] {
            slot.read_image([&](std::size_t size, const SourceCache::ReadRange& read) {
                expect(size > 0, "opened cache has content");
                char byte{};
                read(size - 1, {&byte, 1});
                std::ofstream edit(database, std::ios::binary | std::ios::app);
                edit.put('\0'); // Simulate an external writer ignoring the cache lock.
            });
        }, "source-cache-file-changed");
        slot.save(before);
    }
#endif
    f.write("src/live.sql", "SELECT freshGenerationNeedle;\n");
    rejected([&] { SourceDiscoveryIndex stale(f.options, cache); });
    f.publish();
    {
        SourceDiscoveryIndex refreshed(f.options, cache);
        const auto result = refreshed.query(f.options, {"freshGenerationNeedle"});
        expect(result.at("cache").at("status") == "rebuilt" &&
                result.at("results")[0].at("candidates").size() == 1, "generation replacement");
    }
    expect(std::count_if(fs::directory_iterator(cache), fs::directory_iterator{}, [](const auto& entry) {
        return entry.path().extension() == ".sqlite";
    }) == 1, "one generation per binding");
#ifdef _WIN32
    fixture_private_acl(database, true);
#else
    fs::permissions(database, fs::perms::group_read, fs::perm_options::add);
#endif
    rejected([&] { SourceDiscoveryIndex unsafe(f.options, cache); }, "source-cache-unsafe-file");
#ifdef _WIN32
    fixture_private_acl(database);
#else
    fs::permissions(database, fs::perms::group_read, fs::perm_options::remove);
#endif
    const auto displaced = database.string() + ".original";
    fs::rename(database, displaced);
    fs::create_symlink(displaced, database);
    rejected([&] { SourceDiscoveryIndex unsafe(f.options, cache); });
    fs::remove(database);
    fs::create_hard_link(displaced, database);
    rejected([&] { SourceDiscoveryIndex unsafe(f.options, cache); }, "source-cache-unsafe-file");
    fs::remove(database);
    fs::rename(displaced, database);
    const std::string key = database.stem().string();
    {
        SourceCache held(cache, key);
        rejected([&] { SourceCache collision(cache, key); }, "source-cache-busy");
    }
    const auto pending = cache / (key + ".pending");
    { std::ofstream partial(pending); partial << "partial"; }
#ifdef _WIN32
    fixture_private_acl(pending);
#else
    fs::permissions(pending, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
#endif
    {
        SourceDiscoveryIndex recovered(f.options, cache);
        expect(!fs::exists(pending), "interrupted pending reclaimed");
        expect(recovered.query(f.options, {"freshGenerationNeedle"}).at("cache").at("status") == "restored", "old publication survives interruption");
    }
#ifdef _WIN32
    fixture_private_acl(cache, true);
#else
    fs::permissions(cache, fs::perms::group_read, fs::perm_options::add);
#endif
    rejected([&] { SourceDiscoveryIndex unsafe(f.options, cache); }, "source-cache-invalid-directory");
}
void prepared_cache_checks(const fs::path& parent) {
    for (const std::string change : {"quiet", "unavailable", "dirty", "bytes", "membership", "link", "profile",
                                     "ignore", "output", "after-write", "total-limit", "file-limit"}) {
        Fixture f(parent);
        auto& options = f.options;
        options.profile_dir = fs::absolute(f.base / "profiles");
        fs::create_directories(options.profile_dir);
        const auto profile = options.profile_dir / "automatic-fixture.json";
        {
            std::ofstream stream(profile);
            stream << Json{{"schemaVersion", "shin.profile.v1"}, {"id", "automatic-fixture"},
                {"sourceLabel", "Automatic fixture"}, {"automaticProjectFiles", true}, {"bootstrapOnly", true},
                {"sourceFactRoots", {"."}}, {"sourceFactExtractors", {"language"}},
                {"sourceFactMaxFiles", 100}, {"sourceFactMaxFileBytes", 65536}}.dump();
        }
        options.profile = make_profile("automatic-fixture", options.profile_dir);
        f.write("README.md", "# Example\n\n[asset](target.bin)\n");
        f.write("target.bin", "asset");
        f.write("src/action.js", "export const bootstrapWitness = 33;\n");
        f.publish();
        const auto lock = lock_index_for_read(options.out_root);
        const auto cache = fs::absolute(f.base / "prepared-cache");
        bool injected = false;
        std::function<bool()> watch;
        if (change != "unavailable") watch = [&] {
            if (change == "after-write" && !injected && fs::exists(cache)) {
                for (const auto& entry : fs::directory_iterator(cache)) {
                    if (entry.path().extension() != ".sqlite") continue;
                    f.write("src/late.js", "export const late = 1;\n");
                    injected = true;
                    break;
                }
            }
            // Even a missed event must not authorize stale content.
            return change != "dirty";
        };
        options.generation_admission = GenerationAdmission::reuse(options, generation_fingerprint(options), nullptr, watch);
        expect(bool(options.generation_admission), "missing bootstrap admission");
        SourceDiscoveryIndex prepared(options, {}, options.generation_admission.get());
        SnapshotLoadLimits limits;
        if (change == "quiet" || change == "unavailable" || change == "dirty") {
            const auto expected = prepared.query(options, {"bootstrapWitness"}).at("results")[0].at("candidates");
            prepared.persist_prepared_cache(cache, limits);
            rejected([&] { prepared.persist_prepared_cache(cache, limits); }, "source-cache-already-persisted");
            SourceDiscoveryIndex restored(options, cache);
            const auto actual = restored.query(options, {"bootstrapWitness"});
            expect(actual.at("cache").at("status") == "restored" && !expected.empty() &&
                   actual.at("results")[0].at("candidates") == expected,
                   "fresh image must restore the exact prepared results");
            continue;
        }
        if (change == "membership") f.write("src/added.js", "export const added = 1;\n");
        if (change == "link") fs::remove(options.root / "target.bin");
        if (change == "ignore") f.write("src/.gitignore", "action.js\n");
        if (change == "total-limit") limits.maximum_payload_bytes = 16;
        if (change == "file-limit") limits.maximum_file_bytes = 16;
        if (change == "bytes" || change == "profile" || change == "output") {
            const auto file = change == "bytes" ? options.root / "src/action.js" :
                change == "profile" ? profile : options.out_root / kGeneratedDir / "documents.jsonl";
            const auto mtime = fs::last_write_time(file);
            auto body = read_file(file);
            body.at(0) = 'X';
            { std::ofstream out(file, std::ios::binary | std::ios::trunc); out << body; }
            fs::last_write_time(file, mtime);
        }
        rejected([&] { prepared.persist_prepared_cache(cache, limits); },
                 change.ends_with("-limit") ? "snapshot-memory-budget-exceeded" : "");
        if (change == "after-write") {
            expect(injected, "closing verification must inspect the committed cache");
            rejected([&] { (void)prepared.query(options, {"bootstrapWitness"}); }, "source-discovery-invalidated");
        } else expect(!fs::exists(cache), "failed verification must not start the write");
    }
}

void published_cache_transfer_checks(const fs::path& parent) {
    const auto configure_admission_profile = [](Fixture& fixture) {
        fixture.options.profile_dir = fs::absolute(fixture.base / "profiles");
        fs::create_directories(fixture.options.profile_dir);
        const auto profile_path = fixture.options.profile_dir / "source-discovery-fixture.json";
        const Json profile = {{"schemaVersion", "shin.profile.v1"}, {"document", "fixture"},
            {"status", "active"}, {"summary", "source discovery admission fixture"},
            {"id", "source-discovery-fixture"}, {"sourceLabel", "source discovery fixture"},
            {"rootFiles", {"README.md"}}, {"sourceFactRoots", {"src"}},
            {"sourceFactExtensions", {".sql"}}, {"sourceFactExtractors", {"language"}}};
        std::ofstream stream(profile_path);
        stream << profile.dump();
        stream.close();
        expect(!stream.fail(), "write admission profile");
        fixture.options.profile = make_profile("source-discovery-fixture", fixture.options.profile_dir);
    };

    Fixture f(parent);
    configure_admission_profile(f);
    const std::string content = "SELECT transferredPublicationNeedle;\n";
    f.write("src/live.sql", content);
    f.publish();

    auto candidate = f.options;
    candidate.out_root = fs::absolute(f.base / "candidate-index");
    const auto generated = generate_outputs(candidate.profile, candidate.root);
    shin::generated_io::publish_snapshot(candidate.out_root, kGeneratedDir, generated.files);
    candidate.generation_admission = GenerationAdmission::reuse(candidate, generation_fingerprint(candidate));
    expect(bool(candidate.generation_admission), "candidate generation admission");
    auto published = f.options;
    published.generation_admission = candidate.generation_admission->published_copy(candidate, published);

    const auto cache = fs::absolute(f.base / "published-cache");
    SourceDiscoveryIndex prepared(candidate);
    const auto expected = prepared.query(candidate, {"transferredPublicationNeedle"});
    const std::string private_query = "neverPersistThisPrivateQuery731";
    (void)prepared.query(candidate, {private_query});
    const auto before = prepared.preparation_metrics();
    expect(before.at("index_builds") == 1 && before.at("files") == 1 &&
           before.at("source_bytes") == content.size() && before.at("chunks") > 0,
           "preparation metrics describe the actual source build");

    auto wrong_root = published;
    wrong_root.root = fs::absolute(f.base / "another-root");
    rejected([&] { prepared.persist_published_cache(wrong_root, cache); }, "source-discovery-binding-mismatch");
    auto wrong_profile = published;
    wrong_profile.profile.id += "-other";
    rejected([&] { prepared.persist_published_cache(wrong_profile, cache); }, "source-discovery-binding-mismatch");
    auto wrong_snapshot = published;
    wrong_snapshot.out_root = fs::absolute(f.base / "other-generation");
    wrong_snapshot.profile.default_topic = "different-fixture-topic";
    const auto other_generated = generate_outputs(wrong_snapshot.profile, wrong_snapshot.root);
    shin::generated_io::publish_snapshot(wrong_snapshot.out_root, kGeneratedDir, other_generated.files);
    wrong_snapshot.generation_admission = GenerationAdmission::reuse(
        wrong_snapshot, generation_fingerprint(wrong_snapshot));
    rejected([&] { prepared.persist_published_cache(wrong_snapshot, cache); }, "source-discovery-snapshot-changed");

    {
        auto candidate_lock = lock_index_for_read(candidate.out_root);
        auto published_lock = lock_index_for_read(published.out_root);
        prepared.persist_published_cache(published, cache);
    }
    for (const auto& file : fs::directory_iterator(cache)) {
        if (file.path().extension() != ".sqlite") continue;
        const auto bytes = read_file(file.path());
        expect(bytes.find(private_query) == std::string::npos &&
               bytes.find(to_lower(private_query)) == std::string::npos &&
               bytes.find("query_text") == std::string::npos && bytes.find("query_stems") == std::string::npos,
               "query text and normalization tables cannot enter a transferred cache");
    }
    const auto transferred = prepared.preparation_metrics();
    expect(transferred.at("cache_status") == "persisted" && transferred.at("index_builds") == 1 &&
           transferred.at("persist_ms").is_number(), "transfer reports persistence without rebuilding");
    expect(transferred.at("transfer_ms").get<double>() >=
               transferred.at("transfer_verify_ms").get<double>() + transferred.at("transfer_snapshot_ms").get<double>() &&
           transferred.at("transfer_verify_ms").get<double>() >= 0 && transferred.at("transfer_snapshot_ms").get<double>() >= 0,
           "transfer components must fit the measured transfer interval");
    SourceDiscoveryIndex restored(published, cache);
    const auto actual = restored.query(published, {"transferredPublicationNeedle"});
    expect(actual.at("cache").at("status") == "restored" && actual.at("reuse").at("index_builds") == 0 &&
           actual.at("results")[0].at("candidates") == expected.at("results")[0].at("candidates"),
           "published cache restores with query parity");

    // Each failure starts from fresh admissions so an earlier metadata change
    // cannot mask a missing source, profile, dependency or output fence.
    for (const auto* mutation : {"source", "membership", "link", "profile", "candidate-output", "published-output"}) {
        Fixture mutated(parent);
        configure_admission_profile(mutated);
        mutated.write("README.md", "# Transfer fixture\n\n[dependency](target.bin)\n");
        mutated.write("target.bin", "present");
        mutated.write("src/live.sql", content);
        mutated.publish();
        auto stale_candidate = mutated.options;
        stale_candidate.out_root = fs::absolute(mutated.base / "candidate-index");
        const auto stale_generated = generate_outputs(stale_candidate.profile, stale_candidate.root);
        shin::generated_io::publish_snapshot(stale_candidate.out_root, kGeneratedDir, stale_generated.files);
        stale_candidate.generation_admission = GenerationAdmission::reuse(stale_candidate,
            generation_fingerprint(stale_candidate));
        auto stale_published = mutated.options;
        stale_published.generation_admission = stale_candidate.generation_admission->published_copy(
            stale_candidate, stale_published);
        SourceDiscoveryIndex stale_prepared(stale_candidate);
        const std::string change(mutation);
        if (change == "membership") mutated.write("src/added.sql", "SELECT added;\n");
        else if (change == "link") fs::remove(mutated.options.root / "target.bin");
        else {
            const auto path = change == "source" ? mutated.options.root / "src/live.sql" :
                change == "profile" ? fs::path(mutated.options.profile.config_source) :
                (change == "candidate-output" ? stale_candidate.out_root : stale_published.out_root) /
                    kGeneratedDir / "documents.jsonl";
            const auto mtime = fs::last_write_time(path);
            auto bytes = read_file(path);
            bytes.at(0) = bytes.at(0) == 'x' ? 'y' : 'x';
            { std::ofstream stream(path, std::ios::binary | std::ios::trunc); stream << bytes; }
            fs::last_write_time(path, mtime);
        }
        const auto refused_cache = fs::absolute(mutated.base / "published-cache");
        rejected([&] { stale_prepared.persist_published_cache(stale_published, refused_cache); });
        expect(!fs::exists(refused_cache), "changed closure persisted a source cache");
    }
}
}  // namespace
}  // namespace shin::context

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[2]) == "--capacity") {
            shin::context::source_capacity_checks(argv[1]);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[2]) == "--large-automatic") {
            shin::context::large_automatic_source_checks(argv[1]);
            return 0;
        }
        if (argc != 2) return 2;
        shin::context::check(argv[1]);
        shin::context::compound_identifier_checks(argv[1]);
        shin::context::natural_language_checks(argv[1]);
        shin::context::web_source_checks(argv[1]);
        shin::context::automatic_source_checks(argv[1]);
        shin::context::structure_source_checks(argv[1]);
        shin::context::operation_checks(argv[1]);
        shin::context::mixed_impact(argv[1]);
        shin::context::script_resolution_checks(argv[1]);
        shin::context::script_partial_checks(argv[1]);
        shin::context::script_usage_checks(argv[1]);
        shin::context::script_reuse_checks(argv[1]);
        shin::context::module_impact(argv[1]);
        shin::context::jsx_controls(argv[1]);
        shin::context::source_language_relation_checks(argv[1]);
        shin::context::resident_checks(argv[1]);
        shin::context::snapshot_checks(argv[1]);
        shin::context::context_checks(argv[1]);
        shin::context::disk_checks(argv[1]);
        shin::context::prepared_cache_checks(argv[1]);
        shin::context::published_cache_transfer_checks(argv[1]);
        std::cout << "source discovery: source binding, selection, limits and redaction passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
