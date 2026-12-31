#include "shin/observer/observer.h"
#include "../src/source_view.h"
#if SHIN_OBSERVER_SOURCE_DISCOVERY
#include "../src/local_context_delivery.h"
#endif

#include <algorithm>
#include <iostream>
#include <map>
#include <source_location>
#include <sstream>

namespace {
using shin::observer::Json;
void check(bool value, std::source_location at = std::source_location::current()) {
    if (!value) throw std::runtime_error("source view assertion failed at line " + std::to_string(at.line()));
}

Json body(std::string text, std::string path = "src/example.cpp") {
    return {{"path", path}, {"start_line", 7}, {"end_line", 9}, {"source_content_hash", "fnv1a64:1234567890123456"},
            {"span_hash", "fnv1a64:abcdefabcdefabcd"}, {"state", "complete"}, {"text", std::move(text)},
            {"role", "selected"}, {"byte_start", 50}, {"byte_end", 70}, {"range_origin", "bounded-text-fallback"}};
}

Json envelope(Json bodies) {
    return {{"schema_version", "shin.observer-source-context.v1"}, {"project_id", "test"},
        {"workspace_id", "test-main"}, {"binding_key", "bound"}, {"live_source_verified", true},
        {"source_context", {{"ok", true}, {"snapshot_id", "fnv1a64:abcdefabcdefabcd"},
            {"context", {{"bodies", std::move(bodies)}, {"omissions", Json::array()},
                         {"collection_complete", true}, {"relations", Json::array()}}}}}};
}

std::map<std::size_t, std::string> verify(const std::string& view) {
    const auto header = Json::parse(view.substr(5, view.find('\n') - 5));
    const auto footer = view.rfind("\nEND ");
    check(footer != std::string::npos && view.back() == '\n');
    const auto receipt = Json::parse(view.substr(footer + 5));
    check(receipt.at("sha256") == shin::observer::digest(view.substr(0, footer + 1)));
    check(receipt.at("payload_bytes") == footer + 1 && receipt.at("answer_complete") == false);
    std::map<std::size_t, std::string> bodies;
    std::map<std::size_t, std::size_t> physical_lines;
    std::istringstream input(view);
    std::string line;
    std::size_t active = 0;
    while (std::getline(input, line)) {
        check(line.size() <= 1900);
        if (line.starts_with("SOURCE ")) {
            const auto separator = line.find(' ', 7);
            check(std::stoul(line.substr(7, separator - 7)) > 0);
            const auto locator = Json::parse(line.substr(separator + 1));
            const auto index = std::stoul(line.substr(7, separator - 7));
            if (header.at("schema_version") == "shin.source-view.v2") {
                const auto& columns = header.at("locator_columns");
                check(locator.is_array() && locator.size() == columns.size());
                const auto first = std::find(columns.begin(), columns.end(), "start_line");
                check(first != columns.end());
                physical_lines[index] = locator.at(static_cast<std::size_t>(first - columns.begin())).get<std::size_t>();
            } else {
                check(locator.is_object());
                physical_lines[index] = locator.at("start_line").get<std::size_t>();
            }
        } else if (line.starts_with("TEXT ")) { active = std::stoul(line.substr(5)); bodies[active] = ""; }
        else if (line.starts_with('L') && line.size() > 1 && line[1] >= '0' && line[1] <= '9') {
            const auto offset = std::stoul(line.substr(line.find('+') + 1));
            check(active != 0 && bodies[active].size() == offset);
            check(physical_lines.at(active) == std::stoul(line.substr(1)));
            const auto segment = Json::parse(line.substr(line.find(' ') + 1)).get<std::string>();
            check(segment.size() <= 256);
            physical_lines[active] += static_cast<std::size_t>(std::count(segment.begin(), segment.end(), '\n'));
            bodies[active] += segment;
        }
    }
    check(receipt.at("shown").size() == bodies.size());
    return bodies;
}

void grouped_omissions() {
    using shin::observer::source_view;
    auto grouped = envelope(Json::array({body(std::string(750, 'a')), body(std::string(600, 'b'))}));
    auto& omissions = grouped["source_context"]["context"]["omissions"];
    for (int i = 0; i < 16; ++i)
        omissions.push_back({{"path", "src/" + std::string(129, 'p') + "/" + std::to_string(i % 12) + ".ts"},
            {"reason", "related-body-budget"}, {"role", "related"}});
    omissions[14]["target_symbol"] = "owner";
    omissions[14]["start_line"] = 7;
    omissions[14]["end_line"] = 16;
    omissions[15]["reason"] = "related-file-too-large";
    const auto packed = source_view(grouped, 5300);
    check(verify(packed).size() == 2 && packed.size() <= 5300);
    Json expanded = Json::array();
    std::istringstream rows(packed);
    std::string line;
    while (std::getline(rows, line)) if (line.starts_with("OMISSION ")) {
        auto item = Json::parse(line.substr(9));
        if (!item.contains("paths")) expanded.push_back(item);
        else for (const auto& path : item.at("paths"))
            expanded.push_back({{"path", path}, {"reason", item.at("reason")}, {"role", item.at("role")}});
    }
    check(expanded == omissions && packed.find("\"upstream_omissions\":16") != std::string::npos);
}

template<class F> void rejects(F operation) {
    bool rejected = false;
    try { operation(); } catch (const std::exception&) { rejected = true; }
    check(rejected);
}

#if SHIN_OBSERVER_SOURCE_DISCOVERY
void context_delivery() {
    using shin::observer::LocalContextDelivery;
    shin::observer::Config config;
    config.binding_key = "bound";
    config.binding = {{"project_id", "test"}, {"workspace_id", "test-main"}};
    const auto native = envelope(Json::array({body(std::string(9000, 'x'))})).at("source_context");
    const Json scope = {{"source_roots", Json::array({"src"})}};
    Json response = {{"ok", true}, {"command", "query"},
        {"phase_ms", {{"retrieval", 3.0}, {"final_verification", 2.0}}}};
    LocalContextDelivery delivery(response, config);
    delivery.query({{"snapshot_id", native.at("snapshot_id")}, {"evidence", Json::array()}}, native, scope);
    delivery.summarize(100);
    // A selected native body can be omitted by the view budget. The summary
    // describes actual delivery, while the footer remains independently usable.
    check(verify(response.at("source_context")).empty());
    const auto& summary = response.at("context_result");
    check(summary.at("source_fragments_shown") == 0 && summary.at("evidence") == "empty");
    check(summary.at("source_basis") == "locators-only" && summary.at("omitted_sources") == Json::array({1}));
    check(summary.at("next_action") == "use-authorized-direct-sources");
    check(summary.at("performance").at("retrieval_ms") == 3 && summary.at("performance").at("verification_ms") == 2);
    check(response.at("snapshot_id") == native.at("snapshot_id") && response.at("source_scope") == scope);
    check(!response.at("answer_complete").get<bool>() && !summary.at("answer_assessed").get<bool>());

    auto secondary = native;
    secondary["context"]["bodies"].push_back(body("a short example", "src/other.cpp"));
    delivery.query({{"evidence", Json::array()}}, secondary, scope);
    check(verify(response.at("source_context")).contains(2) && !delivery.shows_leading_source());

    auto test = body("assertEquals(PACKET_TOO_LARGE, received);", "tests/PacketTest.java");
    test["range_origin"] = "test-assertion-window";
    auto signature = body("void rejectsLargePackets() {", "tests/PacketTest.java");
    signature.update({{"range_origin", "test-declaration-window"}, {"role", "related"}});
    auto crowded = Json::array();
    for (int i = 0; i < 7; ++i) crowded.push_back(body(std::string(1000, 'x'), "src/doc" + std::to_string(i)));
    crowded.push_back(test);
    crowded.push_back(signature);
    delivery.query({{"evidence", Json::array()}}, envelope(crowded).at("source_context"), scope);
    const auto excerpt = verify(response.at("source_context"));
    check(response.at("source_context").get_ref<const std::string&>().size() <= 8192 &&
          excerpt.contains(8) && excerpt.contains(9) && excerpt.size() < crowded.size());

    auto visible = native;
    visible["context"]["bodies"][0]["text"] = "a visible source fragment\n";
    delivery.query({{"evidence", Json::array({{{"path", "docs/contract.md"}}})}}, visible, scope);
    response["source_coverage"] = {{"state", "partial"}};
    response["background_readiness"] = {{"qualified_resources", {{"resource_check", {{"ok", false}}}}}};
    delivery.summarize();
    check(verify(response.at("source_context")).size() == 1 && delivery.shows_leading_source());
    check(response.at("context_result").at("source_fragments_shown") == 1);
    check(response.at("context_result").at("document_records") == 1);
    check(response.at("context_result").at("evidence") == "partial");
    check(response.at("context_result").at("source_basis") == "search-candidates");
    check(!response.at("context_result").contains("omitted_sources"));
    check(response.at("context_result").at("search_checks") == "warning");
    check(!response.at("context_result").contains("jsx_usage"));

    // Two modules can export the same name. Only complete incoming examples
    // actually shown to the client count against a declaration's site total.
    auto owner = body("export const Row = () => <tr />;", "a.tsx");
    owner.update({{"range_origin", "jsx-declaration-window"}, {"target_symbol", "Row"},
                  {"jsx_reference_sites", 5}, {"jsx_consumer_files", 3}});
    auto other = owner;
    other["path"] = "b.tsx";
    auto site = body("<Entry />", "one.tsx");
    site.update({{"role", "related"}, {"relation_kind", "source-jsx"},
                 {"range_origin", "declared-reference-site"}, {"target_symbol", "Row"}, {"target_path", "a.tsx"}});
    auto clipped = site;
    clipped["path"] = "two.tsx";
    clipped["text"] = std::string(3800, '\t');
    auto outgoing = site;
    outgoing["range_origin"] = "syntax-declaration";
    auto examples = envelope(Json::array({owner, other, site, clipped, outgoing})).at("source_context");
    response.erase("source_coverage");
    delivery.query({{"evidence", Json::array()}}, examples, scope);
    delivery.summarize();
    const auto rendered = verify(response.at("source_context"));
    check(rendered.contains(3) && !rendered.contains(4) && rendered.contains(5));
    const auto& usage = response.at("context_result").at("jsx_usage");
    check(response.at("context_result").at("source_basis") == "static-reference-examples");
    check(response.at("context_result").at("omitted_sources") == Json::array({4}));
    check(usage.size() == 2 && usage[0].at("declaration_source") == 1 && usage[1].at("declaration_source") == 2);
    check(usage[0].at("consumer_files") == 3 && usage[0].at("sites_found") == 5 &&
          usage[0].at("sites_shown") == 1 && usage[0].at("sites_omitted") == 4);
    check(usage[1].at("sites_shown") == 0 && usage[1].at("sites_omitted") == 5);
    auto only_count = envelope(Json::array({owner, clipped})).at("source_context");
    delivery.query({{"evidence", Json::array()}}, only_count, scope);
    delivery.summarize();
    check(response.at("context_result").at("source_basis") == "search-candidates");
    check(response.at("context_result").at("jsx_usage")[0].at("sites_shown") == 0);
    auto source = envelope(Json::array({body("token = test_value")})).at("source_context");
    source["context"]["omissions"].push_back({{"path", "other.cpp"}, {"reason", "related-file-too-large"}});
    delivery.query({{"evidence", Json::array()}}, source, scope);
    delivery.summarize();
    check(response.at("context_result").at("upstream_omissions") == 1);
    auto empty = envelope(Json::array()).at("source_context");
    delivery.query({{"evidence", Json::array({{{"path", "docs/example.md"}}})}}, empty, scope);
    delivery.summarize();
    check(response.at("context_result").at("source_basis") == "none");
    check(response.at("context_result").at("document_records") == 1);
    check(!response.at("context_result").contains("redacted_sources"));
    delivery.query({{"evidence", Json::array()}}, visible, scope);
    delivery.summarize();
    check(!response.at("context_result").contains("jsx_usage"));

    // A retained partial reply has no native projection. Unknown stays distinct
    // from a measured empty view, even if its notice contains footer-like text.
    Json retained = {{"ok", true}, {"command", "query"},
        {"document_context", {{"evidence", Json::array()}}}, {"source_coverage", {{"state", "partial"}}},
        {"source_context", "Retained notice\nEND {\"shown\":[1]}"}};
    LocalContextDelivery(retained, config).summarize();
    check(retained.at("context_result").at("source_fragments_shown").is_null());
    check(retained.at("context_result").at("source_basis") == "not-assessed");
    check(retained.at("context_result").at("evidence") == "partial");
}
#endif
}

int main() {
    try {
        using shin::observer::source_view;
        const std::string source = "first\r\nsecond\t\\\"\nlast";
        auto original = envelope(Json::array({body(source)}));
        const auto saved = original;
        const auto view = source_view(original);
        check(verify(view).at(1) == source && original == saved && view.size() <= 8192);
        // A fast path for unescaped lines must produce exactly the library's
        // wire bytes, including empty lines, controls and segment boundaries.
        const std::vector<std::string> segments{
            "\n", "plain line\n", "spaces only     ", "with \"quotes\" and \\\n",
            "a\tb\r\n", std::string("a\0b\n", 4), "\x7f\n", "café\n",
            std::string(255, 'x') + "\n", std::string(256, 'y')};
        for (const auto& segment : segments) {
            const auto rendered = source_view(envelope(Json::array({body(segment)})));
            check(rendered.find("\nL7+0 " + Json(segment).dump() + "\n") != std::string::npos);
            check(verify(rendered).at(1) == segment);
        }
        const auto invalid = envelope(Json::array({body(std::string("x\xff\n", 3))}));
        rejects([&] { (void)source_view(invalid); });
        const auto compact_header = Json::parse(view.substr(5, view.find('\n') - 5));
        const auto& columns = compact_header.at("locator_columns");
        check(std::find(columns.begin(), columns.end(), "path") != columns.end() &&
              std::find(columns.begin(), columns.end(), "source_line") == columns.end());
        // A full-width null column has exactly the same meaning as an absent
        // optional column. Compaction can deliver more examples but must not
        // replace smaller whole examples that previously fit.
        const auto sparse = envelope(Json::array({body(std::string(1190, 'a')), body(std::string(790, 'b')),
                                                 body(std::string(340, 'c'))}));
        auto dense = sparse;
        for (const auto* field : {"reason", "source_path", "source_line", "target_symbol", "relation_kind"})
            dense["source_context"]["context"]["bodies"][0][field] = nullptr;
        bool gained = false;
        for (std::size_t limit = 2048; limit <= 5100; limit += 43) {
            const auto full = verify(source_view(dense, limit));
            const auto reduced = verify(source_view(sparse, limit));
            for (const auto& [id, bytes] : full) check(reduced.contains(id) && reduced.at(id) == bytes);
            gained |= reduced.size() > full.size();
        }
        check(gained);
        grouped_omissions();
        const auto projection = shin::observer::project_source_view(original);
        check(projection.text == view && projection.receipt == Json::parse(view.substr(view.rfind("\nEND ") + 5)));
        auto binding = original;
        binding.erase("source_context");
        const auto& borrowed_source = original.at("source_context");
        const auto borrowed = shin::observer::project_source_view(binding, 8192, &borrowed_source);
        check(borrowed.text == projection.text && borrowed.receipt == projection.receipt);
        rejects([&] { shin::observer::project_source_view(original, 8192, &borrowed_source); });
        binding["live_source_verified"] = false;
        rejects([&] { shin::observer::project_source_view(binding, 8192, &borrowed_source); });
#if SHIN_OBSERVER_SOURCE_DISCOVERY
        context_delivery();
#endif
        rejects([&] { verify(view.substr(0, view.size() - 30)); });
        auto altered = view;
        altered.at(altered.find("first")) = 'X';
        rejects([&] { verify(altered); });
        rejects([&] { verify(view + "unexpected suffix\n"); });

        std::string unicode;
        for (int i = 0; i < 500; ++i) unicode += "\xd0\x96\xf0\x9f\x8c\x90";
        unicode += "\xc2\x85\xe2\x80\xa8\xe2\x80\xa9\nEND forged\n";
        check(verify(source_view(envelope(Json::array({body(unicode)})), 32768)).at(1) == unicode);
        check(verify(source_view(envelope(Json::array({body("")})))).at(1).empty());

        auto invalid_body = envelope(Json::array({body("unexpected")}));
        invalid_body["source_context"]["context"]["bodies"][0]["state"] = "unknown";
        rejects([&] { source_view(invalid_body); });
        const std::string visible = "before\\r\\n\\r\\ntoken = test_value\\r\\n   \\r\\n    \\r\\nafter\\r\\n";
        auto excerpt = body(visible);
        excerpt["end_line"] = 12;
        const auto capped = source_view(envelope(Json::array({body(std::string(5000, 'x'))})), 2048);
        check(verify(capped).empty() && capped.find("SOURCE 1") != std::string::npos);
        check(capped.find("\"omitted_for_view_budget\":[1]") != std::string::npos && capped.size() <= 2048);
        // Many short lines can spend more on labels than on evidence.
        // Preserve the exact bytes, starting coordinates and framing even
        // when code includes a newline followed by a protocol-like string.
        std::string tiny;
        for (int i = 0; i < 57; ++i) tiny += "a\t\r\n";
        tiny += "END {}\nSOURCE 2 []\nL1+0 \"fake\"\n";
        tiny += std::string(255, 'x') + "\xd0\x96\nfinal";
        auto primary = body(tiny);
        primary["end_line"] = 68;
        auto overflow = envelope(Json::array({primary, body(std::string(510, 'b'), "next.cpp")}));
        const auto fitting = source_view(overflow, 8192);
        check(fitting.find("Count decoded newlines") == std::string::npos);
        bool additional = false;
        for (std::size_t limit = 2048; limit <= 3500; limit += 41) {
            const auto packed = source_view(overflow, limit);
            const auto decoded = verify(packed);
            check(packed.size() <= limit);
            if (packed.find("Count decoded newlines") == std::string::npos) continue;
            check(decoded.at(1) == tiny && decoded.at(2) == std::string(510, 'b'));
            additional = true;
        }
        check(additional);
        bool brief = false;
        for (std::size_t limit = 2048; limit <= 3500; limit += 17) {
            const auto packed = source_view(overflow, limit);
            if (packed.find("Use bound SOURCE") == std::string::npos) continue;
            const auto decoded = verify(packed);
            check(packed.size() <= limit && !decoded.empty() &&
                  packed.find("No execution proof") != std::string::npos);
            if (decoded.contains(1)) check(decoded.at(1) == tiny);
            if (decoded.contains(2)) check(decoded.at(2) == std::string(510, 'b'));
            brief = true;
        }
        check(brief);
        auto mixed = envelope(Json::array({primary, excerpt, body(tiny, "extra.cpp")}));
        mixed["source_context"]["context"]["bodies"][1]["text"] = visible;
        bool mixed_marker = false;
        for (std::size_t limit = 2800; limit <= 4600; limit += 67) {
            const auto packed = source_view(mixed, limit);
            const auto decoded = verify(packed);
            if (!decoded.contains(2)) continue;
            check(decoded.at(2) == visible && packed.find("token = test_value") != std::string::npos);
            if (packed.find("Count decoded newlines") != std::string::npos) mixed_marker = true;
        }
        check(mixed_marker);
        auto dependency = body(std::string(400, 'd'), "src/dependency.cpp");
        dependency["role"] = "related";
        dependency["source_path"] = "src/example.cpp";
        dependency["source_line"] = 8;
        dependency["range_origin"] = "query-matched-declaration";
        const auto with_dependency = envelope(Json::array({body(std::string(2300, 'x')), dependency}));
        const auto balanced = source_view(with_dependency, 4096);
        check(verify(balanced).contains(2) && !verify(balanced).contains(1));
        check(balanced.find("intent-then-ranked-fragments-v2") != std::string::npos);
        check(balanced.find("\"source_path\"") != std::string::npos &&
              balanced.find("\"source_line\"") != std::string::npos);
        check(verify(source_view(with_dependency, 8192)).size() == 2);
        auto lookup = with_dependency;
        auto& context = lookup["source_context"]["context"];
        auto& related = context["bodies"][1];
        related["range_origin"] = "whole-related-file";
        auto direct = shin::observer::project_source_view(lookup, 4096);
        check(verify(direct.text).contains(1) && direct.receipt.at("omitted_for_view_budget") == Json::array({2}));
        related["range_origin"] = "query-matched-declaration";
        context["relation_scope"] = "selected-ranges-and-incoming-declared-references";
        check(verify(source_view(lookup, 4096)).contains(1));
        related["range_origin"] = "declared-reference-site";
        check(verify(source_view(lookup, 4096)).contains(2));
        auto ref = body(std::string(2200, 'x'), "src/plan.js");
        ref.update({{"role", "related"}, {"range_origin", "whole-related-file"},
                    {"source_path", "src/execute.js"}, {"source_line", 8}, {"target_symbol", "reviewPlan"}});
        auto named = envelope(Json::array({body("leading"),
            body(std::string(1500, 's'), "src/sibling.js"),
            body("doWork();\nreviewPlan();\n" + std::string(1450, 's'), "src/execute.js"), ref}));
        auto& result = named["source_context"];
        result["results"] = Json::array({{{"query", "Where does the action call reviewPlan?"}}});
        const auto selected = verify(source_view(named, 4096));
        check(selected.size() == 2 && selected.contains(1) && selected.contains(3));
        result["results"][0]["query"] = "Where does the action call reviewPlanner?";
        check(verify(source_view(named, 4096)).contains(2));
        result["results"][0]["query"] = "Who calls reviewPlan?";
        result["context"]["bodies"][3]["source_line"] = 12;
        check(verify(source_view(named, 4096)).contains(2));
        // A named owner plus an exact invocation or markup ID can be
        // decisive even when the lexical file was only the second hit.
        const auto scoped = [](const std::string& path, const std::string& excerpt, const std::string& question) {
            auto request = envelope(Json::array({body("leading"), body(excerpt + std::string(1400, 'x'), path),
                body(std::string(1500, 'z'), "src/unrelated.java")}));
            auto& native = request["source_context"];
            native["results"] = Json::array({{{"query", question}}});
            native["context"]["bodies"][2].update({{"role", "related"}, {"range_origin", "syntax-declaration"}});
            const auto shown = verify(source_view(request, 4096));
            check(shown.size() == 2 && shown.contains(1));
            return shown.contains(2);
        };
        const std::string question = "Where does PackageLoader.open call resolve()?";
        check(scoped("src/PackageLoader.java", "return resolve(input);\n", question));
        check(!scoped("src/PackageLoader.java", "// resolve(input)\n", question));
        check(!scoped("src/PackageLoader.java", "return resolver(input);\n", question));
        check(!scoped("src/OtherPackageLoader.java", "return resolve(input);\n", question));
        const std::string markup = "Where is the loadReceipts query in StockRoom?";
        check(scoped("apps/StockRoom/view.rsx", "  id=\"loadReceipts\"\n", markup));
        check(!scoped("apps/StockRoom/view.rsx", "  label=\"loadReceipts\"\n", markup));
        check(!scoped("apps/StockRoom/view.rsx", "  id=\"loadReceipt\"\n", markup));
        check(!scoped("apps/Other/view.rsx", "  id=\"loadReceipts\"\n", markup));
        Json many = Json::array();
        for (int i = 0; i < 12; ++i) many.push_back(body(std::string(600, 'a'), "src/record" + std::to_string(i) + ".cpp"));
        many[11]["role"] = "related";
        for (std::size_t limit = 8192; limit <= 32768; limit += 1024) {
            const auto bounded = source_view(envelope(many), limit);
            check(bounded.size() <= limit && verify(bounded).contains(12));
        }
        // Keep a second implementation header ahead of its continuation
        // without renumbering either locator or forcing other text to fit.
        many[1]["range_origin"] = "implementation-window";
        many[11]["range_origin"] = "implementation-continuation";
        many[11]["path"] = many[1].at("path");
        const auto paired = source_view(envelope(many), 8192);
        const auto shown = verify(paired);
        check(shown.contains(2) && shown.contains(12) && shown.size() < many.size() &&
              paired.find("\nTEXT 2\n") < paired.find("\nTEXT 12\n"));
        // When space is tight, deliver the operation in the same file
        // before unrelated whole files. Locator numbers remain unchanged.
        many[8]["range_origin"] = "implementation-detail";
        many[8]["path"] = many[1].at("path");
        const auto focused = source_view(envelope(many), 8192);
        const auto detail = verify(focused);
        check(detail.contains(2) && detail.contains(9) && detail.size() < many.size() &&
              focused.find("\nTEXT 2\n") < focused.find("\nTEXT 9\n") &&
              focused.find("\nTEXT 9\n") < focused.find("\nTEXT 12\n"));
        for (const auto* origin : {"referenced-definition", "documented-key"}) {
            many[8]["range_origin"] = origin;
            const auto reference = source_view(envelope(many), 8192);
            check(verify(reference).contains(9) && reference.find("\nTEXT 9\n") < reference.find("\nTEXT 12\n"));
        }
        // A selected copy of a complete dependency keeps the same text
        // priority it had before deduplication. Locator numbers stay fixed.
        auto overlap = Json::array();
        for (int i = 0; i < 10; ++i)
            overlap.push_back(body(std::string(780, 'a'), "src/example" + std::to_string(i) + ".cpp"));
        auto ordinary = verify(source_view(envelope(overlap), 8192));
        check(ordinary.contains(1) && !ordinary.contains(9));
        // A checked operation can already be in a low-ranked body or
        // in a supplement. Only its TEXT moves, never its SOURCE number.
        for (const auto* role : {"selected", "related"}) {
            auto request = envelope(overlap);
            auto& checked = request["source_context"]["context"];
            checked["bodies"][8].update({{"role", role}, {"guarded_operation", true}});
            const auto promoted = source_view(request, 8192);
            const auto contents = verify(promoted);
            check(contents.size() == ordinary.size() && contents.at(9) == overlap[8].at("text").get<std::string>() &&
                  promoted.find("\nSOURCE 1 ") < promoted.find("\nSOURCE 9 ") &&
                  promoted.find("\nTEXT 9\n") < promoted.find("\nTEXT 1\n") &&
                  promoted.find("guarded_operation") == std::string::npos);
            checked["relation_scope"] = "selected-ranges-and-incoming-declared-references";
            check(!verify(source_view(request, 8192)).contains(9));
            checked.erase("relation_scope");
            checked["policy"] = "verified-selected-spans";
            check(!verify(source_view(request, 8192)).contains(9));
        }
        // A whole import cannot crowd the ranked code out of a small view.
        auto oversized = overlap;
        oversized[9]["role"] = "related";
        oversized[9]["range_origin"] = "whole-related-file";
        oversized[9]["text"] = std::string(2700, 'z');
        const auto prioritized = verify(source_view(envelope(oversized), 8192));
        check(prioritized.contains(5) && !prioritized.contains(10));
        overlap[8]["also_related"] = true;
        auto deduplicated = verify(source_view(envelope(overlap), 8192));
        check(deduplicated.contains(1) && deduplicated.contains(9) && deduplicated.size() == ordinary.size());
        overlap[8].erase("also_related");
        for (int i = 1; i < 8; ++i) overlap[i]["range_origin"] = "implementation-window";
        overlap[8]["range_origin"] = "referenced-definition";
        const auto concrete = verify(source_view(envelope(overlap), 8192));
        check(concrete.contains(1) && concrete.contains(9));
        rejects([&] { source_view(original, 2047); });
        rejects([&] { source_view(original, 32769); });
        auto unverified = original;
        unverified["live_source_verified"] = false;
        rejects([&] { source_view(unverified); });
        rejects([&] { source_view(envelope(Json::array({body("x", std::string(2000, 'x'))}))); });

        auto read = original;
        read["schema_version"] = "shin.observer-source-read.v1";
        read["source_read"] = {{"ok", true}, {"snapshot_id", "fnv1a64:abcdefabcdefabcd"}, {"complete", true},
                               {"evidence", original["source_context"]["context"]}};
        read.erase("source_context");
        check(verify(source_view(read)).at(1) == source);
        auto inspected = saved;
        inspected["schema_version"] = "shin.observer-source-inspection.v1";
        inspected["source_inspection"] = {{"ok", true}, {"root", "/fixture"}, {"path", "src/example.cpp"},
            {"snapshot_id", "fnv1a64:abcdefabcdefabcd"},
            {"coverage", {{"complete", false}, {"unprobed_records", nullptr}}},
            {"records", Json::array()},
            {"relation_page", {{"offset", 0}, {"total", 1}, {"returned", 1}, {"remaining", 0}, {"next_cursor", nullptr}}},
            {"relations", {{"total", 1}, {"omitted", 0}, {"complete", true}, {"offset", 0}, {"scope", "one-hop-resolved-declared-links"},
                           {"items", Json::array({{{"path", "dep.cpp"}, {"direction", "outgoing"}}})}}}};
        for (int i = 0; i < 30; ++i) inspected["source_inspection"]["records"].push_back({
            {"id", "record:" + std::to_string(i)}, {"record_type", "source_operation"},
            {"symbol_name", "operation" + std::to_string(i)}, {"title", "unused title"},
            {"start_line", i + 1}, {"end_line", i + 2}, {"evidence_kind", "source-code"},
            {"verification_level", "source-observed"}});
        const auto inventory_full = Json::parse(source_view(inspected, 32768));
        check(inventory_full.at("records").size() == 30 && inventory_full.at("relations").size() == 1);
        check(inventory_full.at("records")[0].at("name") == "operation0");
        const auto inventory_small_text = source_view(inspected, 2048);
        const auto inventory_small = Json::parse(inventory_small_text);
        check(inventory_small_text.size() <= 2048 && inventory_small.at("native_coverage").at("unprobed_records").is_null());
        check(inventory_small.at("view").at("omitted_records").get<std::size_t>() + inventory_small.at("records").size() == 30);
        check(inventory_small.at("view").at("omitted_relations").get<std::size_t>() + inventory_small.at("relations").size() == 1);
        check(inventory_small.at("relations").size() == 1 && !inventory_small.at("records").empty());

        auto& native = inspected.at("source_inspection");
        auto& links = native.at("relations");
        links.update({{"total", 25}, {"offset", 9}, {"complete", false}, {"omitted", 9},
                      {"scope", "incoming-jsx-sites"}, {"symbol", "Panel"}, {"items", Json::array()}});
        native["records"] = Json::array();
        for (int line = 10; line <= 25; ++line)
            links["items"].push_back({{"source_path", std::string(120, 'a') + ".tsx"}, {"source_line", line},
                {"direction", "incoming"}, {"target_symbol", "Panel"}, {"kind", "source-jsx"}});
        native["relation_page"] = {{"offset", 9}, {"total", 25}, {"returned", 16}, {"remaining", 0}, {"next_cursor", nullptr}};
        const auto compact = Json::parse(source_view(inspected, 2048));
        const auto& page = compact.at("relation_page");
        const auto delivered = compact.at("relations").size();
        check(delivered > 0 && delivered < 16 && page.at("returned") == delivered);
        check(page.at("offset") == 9 && page.at("remaining") == 16 - delivered && page.at("next_cursor").is_string());
        check(compact.at("relations").back().at("source_line") == 9 + delivered);
        std::cout << "source view tests passed\n";
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
