#include "source_discovery_fixture.h"
#include "generated_snapshot.h"
#include "source_actions.h"
#include "source_evidence.h"
#include "source_implementation.h"
#include "source_passage.h"
#include "source_query_terms.h"
#include "source_relations.h"

namespace shin::context::discovery_test {
namespace {
constexpr auto shipping = "How does the parcel router select ExpressRail format and retain its origin and destination "
                          "for envelopes, boxes, returns and pallet shipments during packing, dispatch and tracking?";

void evidence_checks() {
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open action tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const auto focus = [](const char* question) { return source_query_focus(question, {}, false); };
    expect(focus("Which integration tests cover warehouse allocations?") == SourceFocus::integration_tests &&
           focus("Find the unit tests for shipment totals") == SourceFocus::unit_tests &&
           focus("Show me the end-to-end tests for reminders") == SourceFocus::end_to_end_tests &&
           focus("Which regression tests cover tracking?") == SourceFocus::tests,
           "the requested evidence and test scope must survive parsing");
    for (const auto* query : {"What test runner configures the build?", "Where are the test fixtures stored?",
             "Which tests call makeParcel?", "How does shipping work under tests?",
             "Which classes implement tests?", "Which tests cover src/rates.cpp?",
             "Which tests cover Rates.java?", "Which tests use Parcel.weigh?", "Which tests don't run?"})
        expect(!test_focus(focus(query)), "mention, tooling, file or call intent replaced by test ranking");
    expect(!test_focus(source_query_focus("Which tests are not run?", {"tests","not"}, false)),
           "a negative cannot request test evidence");
    expect(test_path_priority(SourceFocus::unit_tests, "src/test/ZipTest.java") >
           test_path_priority(SourceFocus::unit_tests, "src/integrationTest/ZipTest.java") &&
           test_path_priority(SourceFocus::end_to_end_tests, "e2e/zip.spec.ts") >
           test_path_priority(SourceFocus::end_to_end_tests, "src/zip.browser.test.ts") &&
           !test_path_priority(SourceFocus::tests, "src/integration/client.ts") &&
           !test_path_priority(SourceFocus::tests, "docs/tests/cases.md"),
           "distinguish test roles, fixtures, normal code and documentation");
    expect(family_call_site("railpack3.Packet p = job.send();", "railpack", "send") &&
           family_call_site("return RailPackClient.shared().send(x);", "railpack", "send") &&
           !family_call_site("RailPackers.shared().send(x);", "railpack", "send") &&
           !family_call_site("RailPack c;\njob.send();", "railpack", "send") &&
           !family_call_site("/* RailPack3 */ job.send();", "railpack", "send") &&
           !family_call_site("RailPack c; job.resend();", "railpack", "send") &&
           !family_call_site("log(\"railpack3.client.send()\");", "railpack", "send"),
           "only a same-line family and matching invocation can refine an excerpt");
    expect(size_guard_operand("while (stream.size() <= FRAME_LIMIT) { pull(); }") == "FRAME_LIMIT" &&
           size_guard_operand("if (message.length > contentLimit) reject();") == "contentLimit" &&
           size_guard_operand("const int LIMIT = 1; // buffer.size() > LIMIT").empty() &&
           size_guard_operand("log(\"if (packet.length > LIMIT)\");").empty() &&
           size_guard_operand("if (stream.size() >= limitless) {}").empty() &&
           size_guard_operand("if (stream.length > Other.LIMIT) {}").empty() &&
           size_guard_operand("if (a.size() > MAX_LIMIT || b.size() > OTHER_LIMIT) {}").empty(),
           "a size comparison must be executable and unambiguous");
    SourcePassageQuery words(raw, shipping, true, false);
    SourceActions actions;
    actions.prepare(words, shipping);
    expect(actions.active() && actions.selects() && !actions.field_expression().empty(),
           "a mixed-case modifier and two distinct tasks");
    const auto rank = [&](const std::string& code) { return actions.passage(words, "ParcelRouter.kt", code); };
    expect(rank("  \"EXPRESSRAIL\" -> parcel.format\n")[0] > 0 &&
           rank("  map.set(\"origin\", parcel.origin)\n")[1] > 0 &&
           rank("  map['origin'] = parcel.origin\n")[1] > 0, "executable alternatives and field stores");
    for (const auto* example : {"// \"EXPRESSRAIL\" -> parcel.format", "/* parcel.put(\"origin\", parcel.origin) */",
             "trace(\"put('origin', parcel.origin)\")", "if (parcel[\"origin\"] == origin) {}",
             "parcel.get(\"origin\", parcel.origin)", "parcel.put(\"unrelatedOrigin\", parcel.origin)",
             "val format = parcel?.format ?: packing", "when (format) { else -> parcel }"}) {
        expect(rank(example) == SourceActions::Scores{}, "a weak selector, read or prose must not nominate an owner");
    }
    // An incidental compound call in the initial match must not hide
    // the actual branch requested by a selection and serialization query.
    const std::string unrelated = "fun label() {\n    return dispatchTracking()\n}\n";
    const std::string decision = "fun choose(parcel: Parcel) {\n    val format = when (parcel.kind) {\n"
                                 "        \"EXPRESSRAIL\" -> parcel.format\n    }\n}\n";
    const Json initial{{"byte_start", 0}, {"byte_end", unrelated.size()}};
    const auto selected = OperationWindows{&words, &actions}.find("ParcelRouter.kt", unrelated + decision, &initial);
    expect(selected.primary && selected.primary->at("span_hash") == fnv1a64(decision),
           "a compound call must not hide a requested selection");
    const std::string scoped = "Where does ParcelRouter.pack choose the ExpressRail format?";
    SourcePassageQuery named(raw, scoped, true, false);
    SourceActions exact;
    exact.prepare(named, scoped);
    const std::string method = "fun pack(parcel: Parcel) {\n    val format = when (parcel.kind) {\n"
                               "        \"EXPRESSRAIL\" -> parcel.format\n    }\n}\n";
    const std::string noise = "fun unpack() {\n    \"EXPRESSRAIL\" -> parcel.format\n}\n";
    const Json span{{"byte_start", 0}, {"byte_end", noise.size()}};
    const auto lookup = [&](const std::string& file, const std::string& input, std::size_t bytes) {
        OperationWindows windows{&named, &exact};
        windows.remaining = bytes;
        return windows.find(file, input, &span).primary;
    };
    const auto body = noise + method;
    const auto match = lookup("ParcelRouter.kt", body, body.size());
    expect(match && match->at("start_line") == 4 && match->at("span_hash") == fnv1a64(method),
           "qualified question must keep the named header and its decision");
    expect(!lookup("Other.kt", body, body.size()) && !lookup("ParcelRouter.kt", body, body.size() - 1) &&
           !lookup("ParcelRouter.kt", noise, noise.size()) && !lookup("ParcelRouter.kt", body + method, 65536),
           "do not substitute another owner, missing method, overload or over-budget method");
}
} // namespace

void add_action_routes(Fixture& f) {
    const std::string route = "fun route(parcel: Parcel) {\n    val format = when (parcel.mode) {\n"
                              "        \"EXPRESSRAIL\" -> parcel.format\n        else -> fallback\n    }\n}\n";
    const std::string emit = "fun pack(parcel: Parcel) {\n    payload.put(\"origin\", parcel.origin)\n"
                             "    payload.put(\"destination\", parcel.destination)\n}\n";
    const std::string pad = "// " + std::string(1000, ' ') + "\n";
    f.write("src/ParcelRouter.kt", "fun origin() { return parcel.origin }\n" + pad + route);
    f.write("src/Envelope.kt", "fun dispatch() { track(parcel) }\n" + pad + emit);
    for (int i = 0; i < 12; ++i)
        f.write("src/Options" + std::to_string(i) + ".kt", "fun tracking() {\n    // " + std::string(shipping) +
                "\n    val format = parcel?.format ?: packing\n    val origin = payload.get(\"origin\")\n}\n");
}

void check_action_routes(SourceDiscoveryIndex& reader, const RuntimeOptions& binding) {
    const auto response = reader.context_at_snapshot(binding, shipping);
    const auto& context = response.at("context");
    const auto& rows = context.at("bodies");
    expect(context.at("file_coverage").at("verified_files").get<int>() <= 16 &&
           response.at("results")[0].at("candidates").size() <= 8, "routed action budgets");
    expect(rows.size() >= 2 && rows[0].at("text").get_ref<const std::string&>().find("-> parcel.format") != std::string::npos &&
           rows[1].at("text").get_ref<const std::string&>().find("parcel.destination") != std::string::npos,
           "both action sites must survive file routing");
}

void test_owner_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    const std::string spec = "src/integrationTest/java/ParcelWeightTest.java";
    const std::string test = "class ParcelWeightTest {\n"
        " @Test void acceptsSmallParcelWeight() { assertTrue(ok()); /* \"PARCEL_OVER_LIMIT\" */ }\n"
        " @Test\n void rejectsExcessParcelWeight() {\n" + std::string(1700, ' ') +
        "\n  assertEquals(\"PARCEL_OVER_LIMIT\", checkWeight());\n }\n}\n";
    f.write(spec, test);
    f.write("src/test/java/ParcelWeightTest.java",
            "class ParcelWeightTest { @Test void rejectsParcelWeight() { checkWeight(); } }\n");
    f.write("src/ParcelWeight.java", "class ParcelWeight { int weight(int value) { return value; } }\n");
    f.write("src/decoy.spec.ts", "// test('rejects excess parcel weight', () => {});\n");
    f.write("src/weight.spec.ts", "test('rejects excess parcel weight', () => { checkWeight(); });\n");
    f.write("src/reports.java", "class Reports { String code = \"PARCEL_OVER_LIMIT\"; }\n");
    for (int i = 0; i < 6; ++i) f.write("guides/check" + std::to_string(i) + ".md",
        "Which integration test verifies excess parcel weight and PARCEL_OVER_LIMIT?\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    const auto question = "Which integration test rejects excess parcel weight with PARCEL_OVER_LIMIT?";
    Json previous;
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex index(binding, f.base / "cache");
        const auto ask = [&](const char* input) {
            const auto result = index.context_at_snapshot(binding, input);
            expect(result.at("results")[0].at("candidates").size() <= 8, "test query exceeded candidate limit");
            return result.at("context").at("bodies");
        };
        const auto rows = ask(question);
        const auto visible = [&](const Json& row, const char* snippet) {
            const auto start = row.at("byte_start").get<std::size_t>();
            const auto end = row.at("byte_end").get<std::size_t>();
            const auto& text = row.at("text").get_ref<const std::string&>();
            return row.at("path") == spec && start < end && end <= test.size() &&
                test.substr(start, end-start) == text && row.at("span_hash") == fnv1a64(text) &&
                text.find(snippet) != text.npos;
        };
        expect(!rows.empty() && visible(rows.front(), "assertEquals(\"PARCEL_OVER_LIMIT\"") &&
               std::any_of(rows.begin(), rows.end(), [&](const Json& row) {
                   return visible(row, "void rejectsExcessParcelWeight()");
               }), "test declaration or distant assertion lost");
        expect(ask("Which unit test covers parcel weight?").front().at("path") == "src/test/java/ParcelWeightTest.java",
               "explicit unit question was displaced by integration test");
        const auto ordinary = ask("Where is parcel weight implemented without tests?");
        expect(ordinary.dump().find("test-declaration-window") == std::string::npos,
               "test refinement leaked to a negative question");
        const auto scripts = ask("Which tests check excess parcel weight?");
        expect(std::any_of(scripts.begin(), scripts.end(), [](const Json& row) {
            return row.at("path") == "src/weight.spec.ts" && row.at("range_origin") == "test-declaration-window" &&
                   row.at("start_line") == 1 && row.at("end_line") == 1;
        }), "a terminal newline must not add a phantom line to a test title");
        for (const auto& row : scripts)
            expect(row.at("path") != "src/decoy.spec.ts" || row.at("range_origin") != "test-declaration-window",
                   "commented title was promoted to a test declaration");
        expect(rows == ask(question) && (!pass || previous == rows), "test scope leaked between queries or readers");
        previous = rows;
    }
    SourceDiscoveryIndex stale(binding, f.base / "cache");
    f.write(spec, test + "// changed\n");
    rejected([&] { stale.context_at_snapshot(binding, question); }, "source-read-hash-mismatch");
}

void compound_owner_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    f.write("src/codec/Encoder.java", "class Encoder {\n"
        "  void relay() { var frame = railpack3.frame(); frame.execute(); }\n"
        "  boolean big(Packet bytes) { return bytes.size() > PacketBounds.LIMIT; }\n}\n");
    f.write("src/codec/PacketFactory.java", "class PacketFactory {\n"
        " RailPackClient setup() { return client.connectionPool(sharedPool); }\n}\n");
    f.write("src/codec/PacketBounds.java", "class PacketBounds { static final int LIMIT = 90;\n"
        " void drain(Buffer b) { while (b.size() <= LIMIT) b.read(); }\n}\n");
    constexpr auto ask = "Where does the encoder execute outbound RailPack requests, configure shared connection pools and enforce payload size limits?";
    for (int i = 0; i < 9; ++i) f.write("docs/manual" + std::to_string(i) + ".md", std::string(ask) + "\n");
    f.write("src/examples/ClientTest.java", "class ClientTest { /* " + std::string(ask) + " */ }\n");
    f.publish();
    auto options = f.options;
    options.generated_snapshot = GeneratedSnapshot::load(options);
    SourceDiscoveryIndex index(options, f.base / "cache");
    const auto result = index.context_at_snapshot(options, ask);
    const auto& bodies = result.at("context").at("bodies");
    for (const auto* evidence : {"frame.execute()", "connectionPool(sharedPool)", "b.size() <= LIMIT"}) {
        expect(std::any_of(bodies.begin(), bodies.begin() + std::min<Json::difference_type>(
            5, static_cast<Json::difference_type>(bodies.size())), [&](const Json& row) {
                return row.at("text").get_ref<const std::string&>().find(evidence) != std::string::npos;
            }), (std::string("missing implementation evidence for ") + evidence).c_str());
    }
    expect(result.at("results").front().at("candidates").size() <= 8, "candidate cap changed");
    const auto named = index.context_at_snapshot(options, "Where is Encoder.relay defined?");
    expect(named.at("context").at("bodies").front().at("path") == "src/codec/Encoder.java",
           "a subsequent lookup inherited a prior compound preference");
}

void add_dispatch_routes(Fixture& f) {
    const auto separation = "\n// " + std::string(1100, ' ') + "\n";
    f.write("src/web/ScheduledTripResource.java", R"java(package web;
import rail.ScheduledTripStore;
import rail.PassengerIdentity;
import org.springframework.web.bind.annotation.GetMapping;
class ScheduledTripResource {
    private final ScheduledTripStore store;
    private final PassengerIdentity identity;
)java" + separation + R"java(    @GetMapping("/trips")
    String serve(String key) {
        var trip = store
                .lookup(key);
        return prepare(trip);
    }
)java" + separation + R"java(    private String prepare(String trip) {
        return identity.resolve(trip, true);
    }
}
)java");
    f.write("src/rail/ScheduledTripStore.java", R"java(package rail;
public class ScheduledTripStore {
    public String lookup(String key) { return journeys.get(key); }
}
)java");
    f.write("src/rail/PassengerIdentity.java", R"java(package rail;
public class PassengerIdentity {
    public String resolve(String trip) { return "guest"; }
    public String resolve(int trip) { return "other"; }
    public String resolve(String trip, boolean active) { return current(trip, active); }
}
)java");
    for (int i = 0; i < 12; ++i)
        f.write("src/imports/Trip" + std::to_string(i) + ".java",
                "class Trip" + std::to_string(i) + " { void dispatch() {} }\n"
                "// HTTP requests for scheduled trip dispatch, trip definition reads and passenger identity resolution\n");
}

void check_dispatch_routes(SourceDiscoveryIndex& reader, const RuntimeOptions& binding) {
    for (auto question : {
             "Where are scheduled trip HTTP requests handled, trip details loaded and passenger identity resolved?",
             "How does the HTTP handler dispatch scheduled trips, read trip definitions and resolve passenger identity?"}) {
        const auto response = reader.context_at_snapshot(binding, question);
        const auto& rows = response.at("context").at("bodies");
        const auto shown = [&](std::size_t limit, const char* file, const char* snippet) {
            for (std::size_t i = 0; i < std::min(limit, rows.size()); ++i) {
                const auto& text = rows[i].at("text").get_ref<const std::string&>();
                if (rows[i].at("path") == file && text.find(snippet) != text.npos &&
                    rows[i].at("span_hash") == fnv1a64(text)) return true;
            }
            return false;
        };
        expect(shown(3, "src/web/ScheduledTripResource.java", "String serve(") &&
               shown(3, "src/web/ScheduledTripResource.java", ".lookup(key)") &&
               shown(10, "src/web/ScheduledTripResource.java", "identity.resolve(trip, true)") &&
               shown(10, "src/rail/ScheduledTripStore.java", "journeys.get(key)") &&
               shown(10, "src/rail/PassengerIdentity.java", "current(trip, active)"),
               "HTTP entry, data access, local handoff and distinct overload must survive selection");
        expect(response.at("results")[0].at("candidates").size() <= 8, "HTTP dispatch candidate limit");
    }
}

void dispatch_checks(const fs::path& parent) {
    Fixture f(parent);
    f.options.profile.automatic_project_files = true;
    f.options.profile.source_fact_roots = {"."};
    f.options.profile.source_fact_extensions.clear();
    add_dispatch_routes(f);
    f.write("src/rail/Variable.java", "package rail; public class Variable {\n"
        "public void visit(int value) {}\npublic void visit(String... values) {}\n}\n");
    f.write("src/rail/Inherited.java", "package rail; public class Inherited extends Base {\n"
        "public void visit(int value) {}\npublic void visit() {}\n}\n");
    f.write("src/Other.java", "import rail.PassengerIdentity; import rail.Variable; import rail.Inherited;\n"
        "class Other { void run(PassengerIdentity id, Variable v, Inherited base) {\n"
        "id.resolve(4);\nv.visit(4);\nbase.visit(4);\n} }\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(binding);
    const auto graph = reader_source_graph(binding);
    int matched = 0, uncertain = 0;
    for (const auto& edge : graph->links) {
        if (edge.kind != "source-call") continue;
        if (edge.path == "src/Other.java") {
            expect(edge.status != "resolved", "ambiguous, inherited or variadic overload bound");
            ++uncertain;
        }
        if (edge.target == "resolve" && edge.status == "resolved" &&
            edge.source_symbol == "prepare" && edge.target_start_line == 5) ++matched;
    }
    expect(matched == 1 && uncertain == 3, "only one imported method matches by fixed arity");
    SourceDiscoveryIndex reader(binding);
    check_dispatch_routes(reader, binding);
    const auto scope = "Where are scheduled trip HTTP requests handled, trip details loaded and passenger identity resolved?";
    const auto assert_no_flow = [](const Json& result) {
        const auto& candidates = result.at("results").at(0).at("candidates");
        expect(std::none_of(candidates.begin(), candidates.end(), [](const auto& row) {
            return row.value("range_origin", "") == "operation-window";
        }), "ambiguous or excluded handler received a dispatch promotion");
    };
    assert_no_flow(reader.context_at_snapshot(binding,
        "Which tests cover scheduled trip HTTP dispatch, trip details and passenger identity?"));
    assert_no_flow(reader.context_at_snapshot(binding,
        "Where are scheduled trip HTTP requests handled without resolving passenger identity?"));
    // No permissions or byte checks may be inherited from an earlier lookup.
    const auto endpoint = "src/web/ScheduledTripResource.java";
    auto source = read_file(f.options.root / endpoint);
    const auto stamp = fs::last_write_time(f.options.root / endpoint);
    auto edited = source;
    edited.replace(edited.find("lookup"), 6, "update");
    f.write(endpoint, edited);
    fs::last_write_time(f.options.root / endpoint, stamp);
    rejected([&] { reader.context_at_snapshot(binding, scope); }, "source-read-hash-mismatch");
    f.write(endpoint, source);
    source.replace(source.find("ScheduledTripResource"), std::string("ScheduledTripResource").size(),
                   "ScheduledTripEndpoint");
    f.write("src/web/ScheduledTripEndpoint.java", source);
    f.publish();
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    SourceDiscoveryIndex competing(binding);
    assert_no_flow(competing.context_at_snapshot(binding, scope));
}

void action_checks(const fs::path& parent) {
    evidence_checks();
    test_owner_checks(parent);
    compound_owner_checks(parent);
    dispatch_checks(parent);
    Fixture f(parent);
    f.options.profile.source_fact_extensions.push_back(".kt");
    add_action_routes(f);
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    Json first;
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex reader(binding, f.base / "cache");
        for (const auto question : {shipping, "Where does the router pick the ExpressRail format and serialize the origin and destination of a parcel?"}) {
            const auto response = reader.context_at_snapshot(binding, question);
            const auto& bodies = response.at("context").at("bodies");
            expect(bodies.size() >= 2 && bodies[0].at("path") == "src/ParcelRouter.kt" &&
                   bodies[1].at("path") == "src/Envelope.kt", "two different operations must have room to lead");
            for (int i = 0; i < 2; ++i) {
                const auto& b = bodies[i];
                const auto& text = b.at("text").get_ref<const std::string&>();
                const auto expected = i ? "payload.put(\"destination\", parcel.destination)" : "-> parcel.format";
                expect(text.starts_with(i ? "fun pack(" : "fun route(") && text.find(expected) != text.npos &&
                       text.size() <= 720 &&
                       b.at("byte_end").get<std::size_t>() - b.at("byte_start").get<std::size_t>() == text.size() &&
                       b.at("span_hash") == fnv1a64(text), "show statements and headers, never just the path");
            }
            expect(response.at("results")[0].at("candidates").size() <= 8, "candidate budget");
            if (std::string_view(question) == shipping) {
                if (!pass) first = bodies;
                else expect(first == bodies, "restored search must retain the same evidence");
            }
        }
    }
}
} // namespace shin::context::discovery_test
