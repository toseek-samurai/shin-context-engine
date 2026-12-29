#include "source_discovery_fixture.h"
#include "generated_snapshot.h"
#include "source_query_plan.h"
#include "source_routing.h"
#include "source_syntax.h"

namespace shin::context::discovery_test {
namespace {
std::optional<JavaKeyWrite> java_key_write(std::string_view text, std::string_view receiver, std::string_view key) {
    for (const auto& site : java_key_writes(text, receiver, key))
        if (site.eligible() && site.receiver.in(text) == receiver && site.key.in(text) == key) return site;
    return {};
}

void property_site_checks() {
    const std::string path = "src/Canvas.java";
    std::string text = "class Canvas { void bind(Map panel, Map other) {\n"
        "  panel.put(\"shade\", ok);\n  other.set(\"shade\", ok);\n  panel.put(\"tint\", initial);\n"
        "  panel.put(\"tintCode\", initial);\n  panel.put(\"tone\", initial);\n"
        "  item.ifPresent(value -> panel.put(\"spark\", value));\n";
    for (int i = 0; i < 112; ++i) text += "  panel.put(\"item" + std::to_string(i) + "\", value);\n";
    text += "  panel.set(\"tint\", duplicate);\n  go(() -> { panel.put(\"tone\", ignored); });\n"
            "  panel.set(\"lastKey\", value);\n} }\n";
    std::vector<JavaKeyWrite> writes;
    const auto plan = chunk_source_syntax(text, path, 1024, 4096, &writes);
    expect(plan.syntax_complete && plan.coverage_complete && !writes.empty() && writes.size() <= 16,
           "Java partitioning can supply bounded syntax evidence");
    std::size_t rejected_sites = 0;
    for (const auto& site : writes) {
        const auto key = site.key.in(text);
        const bool rejected = key == "tint" || key == "tone" || key == "spark";
        expect(site.eligible() != rejected && key != "lastKey", "a duplicate or nested setter must not supply evidence");
        if (rejected) ++rejected_sites;
    }
    expect(rejected_sites == 3, "a complete traversal distinguishes rejection from absence");
    PropertySites sites;
    sites.remember(path, writes);
    const auto broken = chunk_source_syntax(text + "{", path, 1024, 4096, &writes);
    expect(!broken.syntax_complete && writes.empty(), "a broken parse cannot return the previous file's sites");
    const auto verify = [&](std::string_view receiver, std::string_view key, int line) {
        const auto hit = sites.lookup(path, text, receiver, key);
        expect(hit && hit->write.first == line && hit->write.last == line &&
               hit->write.key.in(text) == key && hit->write.receiver.in(text) == receiver,
               "the receiver and exact key must select one verified statement");
    };
    verify("panel", "shade", 2);
    verify("other", "shade", 3);
    verify("panel", "tintCode", 5);
    expect(!sites.lookup(path, text, "panel", "tint") && !sites.lookup(path, text, "panel", "tone") &&
           !sites.lookup(path, text, "panel", "spark") && !sites.lookup(path, text, "other", "tintCode"),
           "ambiguous, deferred and absent pairs must not acquire a site");
    verify("panel", "lastKey", 122);
    // Even after more distinct writes than there are slots, a miss still
    // gets a full parse. Recycling a slot cannot transfer its peer hint.
    sites.lookup(path, text, "panel", "shade")->peer = std::pair{3, 5};
    for (int i = 0; i < 112; ++i) {
        const auto key = "item" + std::to_string(i);
        verify("panel", key, i + 8);
        expect(!sites.lookup(path, text, "panel", key)->peer, "peer leaked across property sites");
    }
    verify("panel", "shade", 2);
    const std::string second = "src/Overlay.java";
    const std::string body = "class Overlay { void fill(Map panel) { panel.put(\"shade\", ok); } }";
    const auto other = sites.lookup(second, body, "panel", "shade");
    expect(other && other->write.first == 1 && other->write.owner.in(body) == "fill" && !other->peer,
           "the same spelling in a different file needs its own syntax");
}

void competing_writers(const fs::path& parent) {
    const std::string regular = R"(parcel.put("labels", current);)";
    const auto file = [](const std::string& writes) {
        return "class Record { void pack(Map parcel) {\n    " + writes + "\n} }\n";
    };
    const std::string alternatives[] = {
        R"(parcel /* note */ .put("labels", prior);)",
        R"(parcel.put(/* units */ "labels", prior);)",
        "parcel.set( // category\n \"labels\", prior);",
        "parcel /*" + std::string(1440, 'x') + "*/.put(\"labels\", previous);"
    };
    for (const auto& second : alternatives) {
        expect(java_write_key_filter(second) == java_write_key_bits("labels") &&
               java_key_write(file(second), "parcel", "labels").has_value() &&
               !java_key_write(file(regular + "\n" + second), "parcel", "labels"),
               "Java comments cannot change receiver identity or hide a duplicate");
        Fixture f(parent);
        f.options.profile.source_fact_extensions = {".java"};
        f.write("src/A.java", file(regular));
        f.write("src/B.java", file(second));
        f.publish();
        SourceDiscoveryIndex index(f.options);
        const auto result = index.context(f.options, "Where is parcel.labels set?");
        const auto& rows = result.at("results").front().at("candidates");
        expect(!rows.empty() && std::none_of(rows.begin(), rows.end(), [](const auto& row) {
            return row.at("range_origin") == "implementation-detail";
        }), "a competing writer across comments or partitions must keep ordinary search");
    }
}

void add_guide_competition(Fixture& f, int guides) {
    std::string pad;
    for (int i = 0; i < 55; ++i) pad += "// A separate partition in the same source file.\n";
    f.write("src/Dispatch.ts", "export function pack(parcel: Record<string, number>, account: number) {\n"
        "    parcel.zones = enabledZones(account);\n}\n" + pad +
        "function enabledZones(account: number) {\n    return account & 63;\n}\n");
    for (int i = 0; i < guides; ++i)
        f.write("src/Guide" + std::to_string(i) + ".md", "# Guide " + std::to_string(i) +
            "\nThe delivery parcel contains enabled zones for this account. "
            "The parcel.zones field is populated when packing the parcel.\n");
}

void check_guide_competition(SourceDiscoveryIndex& index, const RuntimeOptions& binding, bool routed) {
    const auto answer = index.context_at_snapshot(binding,
        "Where is parcel.zones populated for an account and how is its value computed?");
    const auto& rows = answer.at("results")[0].at("candidates");
    const auto has = [&](int line) {
        return std::any_of(rows.begin(), rows.end(), [&](const Json& row) {
            return row.at("path") == "src/Dispatch.ts" && row.at("start_line") <= line && row.at("end_line") >= line;
        });
    };
    expect(rows.size() <= 8 && has(2) && has(60), "similar guides must leave room for the write and calculation");
    if (routed) {
        const auto& coverage = answer.at("context").at("file_coverage");
        expect(coverage.at("verified_files") <= 16 && coverage.at("more_matching_files") == true,
               "diversification must stay inside the verification budget and report omitted files");
    }
    const auto docs = index.context_at_snapshot(binding, "Which guide documents the enabled zones for a parcel?");
    const auto& guides = docs.at("results")[0].at("candidates");
    expect(!guides.empty() && guides.front().at("path").get<std::string>().ends_with(".md"),
           "explicit documentation questions must retain the guides");
}

void property_chain_limits(const fs::path& parent) {
    const std::string first = "parcel.put(\"labels\", loadLabels());";
    for (const auto& statement : {first, std::string("parcel.put(\"labels\", List.of()); loadLabels();"),
                                 std::string("loadLabels(); parcel.put(\"labels\", List.of());")}) {
        Fixture f(parent);
        f.options.profile.source_fact_extensions = {".java"};
        const auto source = "class Pack {\n  void send(Map parcel) {\n    " + statement +
            "\n  }\n  List loadLabels() {\n    return findLabels();\n  }\n"
            "  List findLabels() {\n    return enabledLabels();\n  }\n"
            "  List enabledLabels() {\n    return List.of();\n  }\n}\n";
        f.write("src/Pack.java", source);
        f.publish();
        SourceDiscoveryIndex index(f.options);
        const auto result = index.context(f.options, "Where is parcel.labels set?");
        const auto& rows = result.at("results").front().at("candidates");
        expect(result.at("limits").at("records_per_file") == 2 && rows.size() == (first == statement ? 2U : 1U) &&
               rows.front().at("start_line") == 3 && rows.front().at("range_origin") == "implementation-detail",
               "an adjacent call must not participate in a property chain");
        if (first != statement) continue;
        const auto& row = rows.back();
        const auto begin = row.at("byte_start").get<std::size_t>();
        const auto end = row.at("byte_end").get<std::size_t>();
        expect(row.at("start_line") == 5 && row.at("end_line") == 13 &&
               row.at("span_hash") == fnv1a64(source.substr(begin, end - begin)) && end - begin <= 640,
               "three adjacent implementations need one exact span within the per-file budget");
    }
}
}

void property_write_checks(const fs::path& parent) {
    property_site_checks();
    competing_writers(parent);
    property_chain_limits(parent);
    {
        Fixture f(parent);
        f.options.profile.source_fact_extensions = {".ts", ".md"};
        add_guide_competition(f, 10);
        f.publish();
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(f.options);
        SourceDiscoveryIndex index(binding);
        check_guide_competition(index, binding, false);
    }
    const std::string route = "src/Render.java";
    const std::string source =
        "package demo;\nimport demo.Shelf;\nimport demo.Memo.Note;\n"
        "class Render {\n  Shelf shelf;\n"
        "  void render(Memo memo, Map viewPayload) {\n"
        "    viewPayload.put(\"colors\", memo.colors(() -> {\n"
        "      return enabledColors();\n    }));\n"
        "    if (result instanceof Result.Success(var data)) save(data);\n  }\n"
        "  List enabledColors() {\n    return shelf.loadColors();\n  }\n}\n";
    const std::string peer = "package demo;\nclass Memo {\n"
        "  List colors(Supplier source) {\n    return source.get();\n  }\n}\n";
    const auto syntax = inspect_source_syntax(source, route);
    expect(syntax.complete && !syntax.error_nodes && syntax.java_calls.size() == 1 &&
           syntax.java_calls[0].deferred, "qualified record patterns preserve deferred calls");
    const std::string with_switch = "class Boxes { int length(Object x) { return switch(x) { "
        "case Result.Some(var n) -> n; default -> 0; }; } }";
    expect(inspect_source_syntax(with_switch, route).complete, "qualified switch record pattern");
    const auto write = java_key_write(source, "viewPayload", "colors");
    expect(write && write->first == 7 && write->last == 9 && write->parameter_type.in(source) == "Memo" &&
           write->receiver.in(source) == "viewPayload" && write->key.in(source) == "colors" &&
           write->owner.in(source) == "render" && write->package.in(source) == "demo" &&
           java_key_peer(peer, *write, source).has_value(), "typed parameter supplies a lexical peer");
    expect(!java_key_peer("package foreign;\n" + peer.substr(14), *write, source) &&
           !java_key_peer("package demo; class Memo { int colors(int i){return i;} void colors(){} }", *write, source),
           "peer alternatives require the same package and one method");
    const auto start = source.find("Result.Success");
    auto broken = source;
    broken.erase(start, 1);
    broken.insert(start, "(");
    expect(!inspect_source_syntax(broken, route).complete && !java_key_write(broken, "viewPayload", "colors"),
           "real syntax errors remain ineligible");
    const auto decoy = [&](const std::string& body) {
        return java_key_write("class Preview { void show(){ " + body + " } }", "viewPayload", "colors");
    };
    expect(!decoy("// viewPayload.put(\"colors\", list);\n") &&
           !decoy("String text = \"viewPayload.put(\\\"colors\\\", list);\";") &&
           !decoy("viewPayload.put(\"colors\" + name, list);") &&
           !decoy("viewPayload.put(\"colors\", list); viewPayload.put(\"colors\", more);") &&
           !decoy("other.viewPayload.put(\"colors\", list);") &&
           !decoy("go(() -> { viewPayload.put(\"colors\", list); });"), "ambiguous or non-code property writer");
    const auto shadow = inspect_source_syntax("package demo; import demo.Shelf; class View { Shelf store;"
        " void show(Object data) { if (data instanceof Box.Inner(var store)) store.loadColors(); } }", route);
    expect(shadow.complete && std::none_of(shadow.relations.begin(), shadow.relations.end(),
        [](const auto& r) { return r.kind == "source-call"; }), "record patterns can hide typed receivers");
    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".java", ".md"};
    f.write(route, source);
    f.write("src/Memo.java", peer);
    f.write("src/Shelf.java", "package demo;\nclass Shelf {\n  List loadColors() {\n    return chosenColors();\n  }\n"
            "  List chosenColors() {\n    return select(id);\n  }\n}\n");
    f.write("src/RenderTests.java", source.substr(0, source.find("class Render")) +
        "class RenderTests { void example(){ viewPayload.put(\"colors\", demo); } }\n");
    const std::string q = "Where is payload.colors assembled and propagated to nested calls?";
    for (int i = 0; i < 10; ++i) f.write("src/guide" + std::to_string(i) + ".md", "# Guide\n" + q + "\n");
    f.publish();
    SourceDiscoveryIndex index(f.options);
    const auto rows = index.context(f.options, q).at("context").at("bodies");
    expect(test_source_path("src/ExampleTest.java") && test_source_path("src/ExampleTests.cs") &&
           !test_source_path("src/Latest.java") && !test_source_path("src/Contest.cs"),
           "test suffixes must preserve case");
    expect(rows.size() >= 5 && rows[0].at("start_line") == 7 && rows[0].at("end_line") == 9 &&
           rows[1].at("path") == "src/Memo.java" && rows[2].at("start_line") == 12 &&
           rows[3].at("path") == "src/Shelf.java" && rows[4].at("start_line") == 6,
           "the producer, peer, callback and same-key declarations should precede documentation");
    for (const auto& question : {"Where is payload.colors documented and set?", "Which tests set payload.colors?",
                                 "Where is payload.colors set instead of card.colors?", "Where is box.colors set?"}) {
        const auto result = index.context(f.options, question);
        const auto& ranked = result.at("results")[0].at("candidates");
        expect(ranked.empty() || ranked.front().at("path") != route ||
            ranked.front().at("start_line") != 7, "other intents and receivers should not nominate this setter");
    }
    for (const auto count : {2, 17}) {
        Fixture competing(parent);
        competing.options.profile.source_fact_extensions = {".java", ".md"};
        for (int i = 0; i < count; ++i) {
            const auto name = "Writer" + std::to_string(i);
            const auto receiver = count == 2 || !i ? "viewPayload" : "other";
            competing.write("src/" + name + ".java", "class " + name + " { void fill(Map viewPayload) {\n    " +
                receiver + ".put(\"colors\", value);\n} }\n");
        }
        competing.write("src/guide.md", q);
        competing.publish();
        const auto fallback = SourceDiscoveryIndex(competing.options).context(competing.options, q);
        const auto& selected = fallback.at("results")[0].at("candidates");
        expect(!selected.empty() && std::none_of(selected.begin(), selected.end(), [](const auto& row) {
            return row.at("range_origin") == "implementation-detail" && row.at("start_line") == 2;
        }), "competing setters or an incomplete writer shortlist must keep ordinary search");
    }
}

namespace {
const std::string palette_query = "Where is payload.palette assembled and propagated to nested calls?";
const std::string palette_peer = "package preview;\nclass Session {\n"
    "  List palette(Supplier value) {\n    return value.get();\n  }\n}\n";
}

void add_property_routes(Fixture& f) {
    add_guide_competition(f, 20);
    expect(java_write_key_bits("pigment209") == java_write_key_bits("palette"),
           "the collision fixture must exercise a false positive");
    const auto mask = java_write_key_filter("item.put(\"palette\", v); other . set (\n\"textures\", v);");
    expect(mask == (java_write_key_bits("palette") | java_write_key_bits("textures")) &&
           !java_write_key_filter("item.put(name, value); item.set(\"field\" + key, value);"),
           "the key filter covers both literal forms but excludes computed names");
    // Sort the key and the verb into different vocabulary rows.
    std::string filler;
    for (int i = 0; i < 1200; ++i) filler += " primer" + std::to_string(i);
    f.write("src/Frame.java", "package preview;\nimport preview.Paint;\nclass Frame {\n"
        "  Paint paint;\n  void render(Session session, Map viewPayload) {\n"
        "    viewPayload.put(\"palette\", session.palette(() -> {\n"
        "      return makePalette();\n    }));\n  }\n"
        "  List makePalette() {\n    return paint.findPalette();\n  }\n"
        "  /*" + filler + "*/\n}\n");
    f.write("src/Session.java", palette_peer);
    f.write("src/Paint.java", "package preview;\nclass Paint {\n  List findPalette() {\n"
        "    return activePalette();\n  }\n  List activePalette() {\n    return select(id);\n  }\n}\n");
    f.write("src/FrameTests.java", "class FrameTests { void render(Map payload) {\n"
        "    payload.put(\"palette\", fixture);\n  }\n}\n");
    f.write("src/Other.java", "class Other { void render(Map payload) {\n"
        "    entry.set(\"palette\", payload);\n  }\n}\n");
    f.write("src/Guide.java", "class Guide { void render(Map payload) {\n"
        "    // payload.put(\"exampleOnly\", ignored);\n  }\n}\n");
    // A mask-only approach would exhaust the window on these collisions.
    // FTS also matches the differently cased token. Only the exact spelling
    // and the file's own write mask together rule out both groups.
    for (int i = 0; i < 10; ++i) {
        const auto n = std::to_string(i);
        f.write("src/Shade" + n + ".java", "class Shade" + n +
            " { void apply(Map payload) { payload.put(\"pigment209\", payload.get(\"Palette\")); } }\n");
        f.write("src/Viewer" + n + ".java", "class Viewer" + n +
            " { void apply(Map payload) { payload.put(\"modes\", payload.get(\"palette\")); } }\n");
    }
    for (int i = 0; i < 24; ++i)
        f.write("manual/palette" + std::to_string(i) + ".md", "# Palette\n" + palette_query + "\n");
    f.write("src/Top.java", "class Top { void fill(Map payload) {\n payload.put(\"shapes\", old);\n} }\n");
    f.write("src/Next.java", "class Next { void fill(Map payload) {\n payload /* other */ .put(/* key */ \"shapes\", data);\n} }\n");
    for (int i = 0; i < 17; ++i) {
        const auto name = "Candidate" + std::to_string(i);
        const std::string extra = i < 2 ? "    viewPayload.set(\"textures\", data);\n" : "";
        f.write("src/" + name + ".java", "class " + name + " { void publish(Map viewPayload) {\n" +
            extra + "    " + (i == 0 ? "viewPayload" : "other") + ".put(\"filters\", data);\n  }\n}\n");
    }
}

Json check_property_routes(Fixture& f, SourceDiscoveryIndex& index, const RuntimeOptions& binding) {
    check_guide_competition(index, binding, true);
    const auto result = index.context_at_snapshot(binding, palette_query);
    const auto& coverage = result.at("context").at("file_coverage");
    const auto& ranked = result.at("results")[0].at("candidates");
    expect(coverage.at("verified_files") == 16 && coverage.at("more_matching_files") == true &&
           coverage.at("matching_files_complete") == false && !coverage.at("query_work_limited").get<bool>(),
           "writer and linked files share the saturated verification window");
    expect(ranked.size() <= 8 && ranked.size() >= 6 && ranked[0].at("path") == "src/Frame.java" &&
           ranked[0].at("start_line") == 6 && ranked[0].at("end_line") == 8 &&
           ranked[1].at("path") == "src/Session.java" && ranked[2].at("start_line") == 10 &&
           ranked[3].at("path") == "src/Paint.java" && ranked[4].at("start_line") == 6,
           "routed writer, typed peer, deferred call and direct targets precede lexical matches");
    for (std::size_t i = 0; i < 5; ++i) {
        const auto& row = ranked[i];
        const auto text = read_file(binding.root / row.at("path").get<std::string>());
        const auto first = row.at("byte_start").get<std::size_t>();
        const auto last = row.at("byte_end").get<std::size_t>();
        expect(row.at("range_origin") == "implementation-detail" && first < last && last <= text.size() &&
               last - first <= 640 && row.at("span_hash") == fnv1a64(text.substr(first, last - first)),
               "routed property evidence needs exact physical ranges");
    }
    const auto no_writer = [](const Json& answer) {
        const auto& rows = answer.at("results")[0].at("candidates");
        return !rows.empty() && std::none_of(rows.begin(), rows.end(), [](const Json& row) {
            return row.at("range_origin") == "implementation-detail" && row.at("path").get<std::string>().ends_with(".java");
        });
    };
    for (const auto* q : {"Where is payload.textures set?", "Where is payload.filters set?", "Where is payload.shapes set?",
                          "Where is payload.palette documented and assembled?", "Which tests set payload.palette?",
                          "Where is item.palette set?", "Where is payload.exampleOnly set?"})
        expect(no_writer(index.context_at_snapshot(binding, q)), "ambiguous, truncated or unrelated writer route");
    expect(no_writer(index.selected_context_at_snapshot(binding, palette_query)) &&
           no_writer(index.query_at_snapshot(binding, {palette_query})), "property search requires full context");
    const auto writer = binding.root / "src/Frame.java";
    const auto original = read_file(writer);
    const auto writer_stamp = fs::last_write_time(writer);
    auto edit = original;
    edit.replace(edit.find("palette"), 7, "pattern");
    f.write("src/Frame.java", edit);
    fs::last_write_time(writer, writer_stamp);
    rejected([&]{ index.context_at_snapshot(binding, palette_query); }, "source-read-hash-mismatch");
    f.write("src/Frame.java", original);
    fs::last_write_time(writer, writer_stamp);
    expect(index.context_at_snapshot(binding, palette_query).at("results")[0].at("candidates") == ranked,
           "a cached writer must still pass the complete file binding");
    const auto path = binding.root / "src/Session.java";
    const auto stamp = fs::last_write_time(path);
    auto changed = palette_peer;
    changed[changed.find("get")] = 's';
    f.write("src/Session.java", changed);
    fs::last_write_time(path, stamp);
    rejected([&]{ index.context_at_snapshot(binding, palette_query); }, "source-read-hash-mismatch");
    f.write("src/Session.java", palette_peer);
    fs::last_write_time(path, stamp);
    expect(index.context_at_snapshot(binding, palette_query).at("results")[0].at("candidates") == ranked,
           "a failed verification must leave no temporary routes behind");
    return ranked;
}
} // namespace shin::context::discovery_test
