#include "source_discovery_fixture.h"
#include "generated_snapshot.h"
#include "source_evidence.h"
#include "source_implementation.h"
#include "source_passage.h"
#include "source_query_terms.h"
#include "source_terminology.h"

namespace shin::context::discovery_test {
namespace {
void guard_role_checks() {
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open guard tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const auto guard = [&](std::string_view code, std::string_view query =
                          "Which guard prevents admitting too many queued parcels at the dock?") {
        return SourcePassageQuery(db.get(), query, true, false).predicate_score(
            code, "src/gate.cpp", SourcePassageQuery::PredicateScope::guard);
    };
    constexpr auto branch = "if (queued_parcels >= dock_capacity()) hold();\n";
    const auto found = guard(branch);
    expect(found.strength.front() && !found.tied && !found.offset, "direct comparison guard");
    for (const auto* decoy : {
            "while (queued_parcels >= dock_capacity()) wait();",
            "if (free()) check(queued_parcels >= dock_capacity());",
            "if (queued_parcels < dock_capacity()) accept();",
            "if (a > b && queued_parcels < dock_capacity()) accept();",
            "if (queued_parcels >= dock_capacity(",
            "if (a > b) log(queued_parcels, dock_capacity());",
            "/* if (queued_parcels >= dock_capacity()) */",
            "if (queued_parcels >= dock_capacity())\n*/",
            "log(\"if (queued_parcels >= dock_capacity())\");"})
        expect(!guard(decoy).strength.front(), "wrong role, direction or masked comparison");
    expect(guard(std::string(branch) + branch).tied, "ambiguous guard in one partition");
    expect(!guard(branch, "Which tests check the queued parcel guard?").strength.front() &&
           !guard(branch, "Where does the dock remove queued parcels?").strength.front(),
           "no decision hints for test or mutation intent");
    expect(!guard("if (review.value(\"changed\") == true) notify();",
                  "How does the writer avoid saving modified records after review?").strength.front() &&
           guard("if (entries > max_changes) return;",
                 "How is processing stopped when the entries limit is exceeded?").strength.front(),
           "a temporal qualifier cannot nominate a guard but a requested condition can");
    constexpr auto pair = "Where does the scanner check lower and upper bounds before reading a record?";
    expect(guard("if (loweridx > upperidx || upperidx > record.size()) fail();", pair).strength.front() &&
           !guard("if (loweridx > upperkey || upperkey > record.size()) fail();", pair).strength.front() &&
           !guard("if (loweridx > upperidx) fail();", pair).strength.front() &&
           !guard("if (record.size() > max) fail();", pair).strength.front(),
           "parallel names need matching suffixes, independent code evidence and main-clause support");
    constexpr auto interval = "Where does the exporter check the first length against the last length?";
    const std::string signature = "bool exporter(int firstlen, int lastlen) {\n";
    const std::string decision = "if (firstlen > lastlen) return false;\n";
    const auto parameters = guard(signature + decision, interval);
    expect(parameters.specific && parameters.parameter_pair && parameters.offset == signature.size(),
           "two explicitly paired units can use a corroborating function signature");
    for (const auto& decoy : {decision, "bool reader(int firstlen, int lastlen) {\n" + decision,
            "bool exporter(int firstlen, int other) {\n" + decision,
            "bool exporter(int firstlen, int other = lastlen) {\n" + decision,
            signature + "}\nbool other() {\n" + decision,
            signature + "auto nested = [&] {\n" + decision,
            "// " + signature + decision, signature + "if (firstlen > lastday) return false;\n",
            signature + "if (firstlen > lastlen + 1) return false;\n"})
        expect(!guard(decoy, interval).parameter_pair,
               "an unbound, nested, differently qualified or modified operand cannot supply a pair");
    expect(!guard(signature + decision, "Where does the exporter check the first and last length?").parameter_pair &&
           !guard(signature + decision, "Where does the exporter check the first price against the last price?").parameter_pair &&
           guard(signature + decision + decision, interval).tied,
           "both phrases must match the same unit and a tied check stays ambiguous");
    const auto remaining = "Which guard checks the remaining disk byte budget?";
    expect(guard("if (bytes > FILE_MAX_BYTES - used) break;", remaining).strength >
           guard("if (bytes > FILE_MAX_BYTES) break;", remaining).strength,
           "remaining capacity and total capacity are different checks");
    const auto cap = SourcePassageQuery(db.get(), "Where is the maximum count of requests enforced?", true, false);
    const auto baseline = cap.statement_score("if (requests > MAX_REQUESTS) notify();", "service.cpp");
    expect(baseline && cap.statement_score("if (requests > MAX_REQUESTS) requests = MAX_REQUESTS;", "service.cpp") > baseline &&
           cap.statement_score("if (requests > MAX_REQUESTS) other = MAX_REQUESTS;", "service.cpp") == baseline &&
           cap.statement_score("if (requests > MAX_REQUESTS) requests = other;", "service.cpp") == baseline,
           "only reassignment of the compared value to the tested bound corroborates a clamp");
    const auto counter = [&](std::string_view name, std::string_view nearby) {
        const auto code = std::string(nearby) + ";\nif (" + std::string(name) + " > MAX_BATCH) " +
                          std::string(name) + " = MAX_BATCH;";
        return cap.statement_score(code, "service.cpp");
    };
    expect(counter("nrequests", "requests") > counter("ntasks", "requests") &&
           counter("nrequests", "requests") > counter("nrequests", "tasks"),
           "a compact counter name needs its full subject nearby");

    constexpr auto cap_question = "Where does dispatch cap its configured parcel count?";
    expect(guard("parcels = pending;\nif (nparcels > MAX_LOAD) nparcels = MAX_LOAD;", cap_question).strength.front() &&
           !guard("tickets = pending;\nif (nparcels > MAX_LOAD) nparcels = MAX_LOAD;", cap_question).strength.front() &&
           !guard("parcels = pending;\nif (nparcels > MAX_LOAD) ntickets = MAX_LOAD;", cap_question).strength.front(),
           "a count abbreviation needs both a nearby literal subject and the matching clamp");
    constexpr auto refusal = "How does dispatch reject parcel counts larger than the limit?";
    expect(!guard("if (parcel_count > max_parcels) max_parcels = parcel_count;", refusal).strength.front() &&
           !guard("if ((int)load->parcel_count > max_parcels)\n  max_parcels = (int)load->parcel_count;", refusal).strength.front() &&
           guard("if (parcel_count > max_parcels) return false;", refusal).strength.front(),
           "recording a peak does not enforce a limit");
    constexpr auto amount = "What limits the number of queued parcels?";
    constexpr auto alternative = "Where is the cap on queued parcels checked?";
    const auto bound = "if (total > max_parcels) return false;";
    expect(guard(bound, amount).specific && guard(bound, alternative).specific &&
           !guard("if (ticket_count > max_parcels) return false;", amount).specific &&
           !guard("if (total > max_tickets) return false;", amount).specific &&
           !guard("if (total < max_parcels) return false;", amount).specific &&
           !guard("if (total > max_parcels || cancel) return false;", amount).specific &&
           !guard("// if (total > max_parcels) return false;", amount).specific,
           "an amount probe requires a single matching upper bound in actual code");
    constexpr auto memory = "Where is available memory checked before building a preview cache?";
    expect(guard("if (mem_left < preview_cache_cost) return;", memory).strength.front() &&
           !guard("if (members < preview_cache_cost) return;", memory).strength.front() &&
           !guard("if (mem_left < required) return;", memory).strength.front(),
           "an abbreviated unit cannot stand alone or match part of a longer word");
    const SourcePassageQuery endpoints(db.get(), pair, true, false);
    const auto lookup = endpoints.guard_lookup("read(loweridx, upperidx);");
    expect(lookup && !lookup->empty() && endpoints.guard_lookup("read(loweridx, upperkey);") == "" &&
           endpoints.guard_lookup("/* read(loweridx, upperidx); */") == "" &&
           endpoints.guard_lookup("log(\"loweridx upperidx\");") == "" &&
           !endpoints.guard_lookup("read(loweridx, upperidx); read(lowerrow, upperrow);") &&
           endpoints.guard_lookup("read(loweridx, upperidx);") == lookup,
           "only one observed parallel spelling can nominate a query-local probe");
}

void guard_excerpt_checks(const fs::path& parent) {
    Fixture f(parent);
    const std::string question = "Which guard prevents admitting too many queued parcels at the dock?";
    const std::string path = "src/loading.cpp";
    std::string code = "void receive() {\n"
        "    // Prevent admitting too many queued parcels at the dock.\n"
        "    while (queued_parcels >= dock_capacity()) wait();\n";
    for (int i = 0; i < 68; ++i) code += "    prepare_unloading();\n";
    const std::string check = "    if (queued_parcels >= dock_capacity()) {\n";
    code += check + "        hold();\n        return;\n    }\n    unload();\n}\n";
    f.write(path, code);
    for (int i = 0; i < 8; ++i)
        f.write("src/helper" + std::to_string(i) + ".cpp", "void report_dock_capacity() {}\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex index(binding, f.base / "cache");
        const auto result = index.context_at_snapshot(binding, question);
        const auto& bodies = result.at("context").at("bodies");
        const auto& rows = result.at("results").front().at("candidates");
        const auto detail = std::find_if(bodies.begin(), bodies.end(), [&](const auto& body) {
            return body.at("role") == "related" && body.at("path") == path &&
                   body.at("text").template get_ref<const std::string&>().find(check) != std::string::npos;
        });
        expect(rows.size() == 8 && detail != bodies.end() && bodies.size() <= 12 &&
               !detail->contains("target_symbol") && detail->at("range_origin") == "implementation-detail",
               "a guard can accompany a wait loop without replacing a file or asserting an owner");
        const auto start = detail->at("byte_start").get<std::size_t>();
        const auto stop = detail->at("byte_end").get<std::size_t>();
        const auto bytes = code.substr(start, stop - start);
        expect(bytes.size() <= 640 && detail->at("text") == bytes &&
               detail->at("span_hash") == fnv1a64(bytes) && detail->at("source_content_hash") == fnv1a64(code) &&
               detail->at("start_line") == 1 + std::count(code.begin(), code.begin() + start, '\n') &&
               detail->at("end_line") == 1 + std::count(code.begin(), code.begin() + stop - 1, '\n'),
               "guard detail is a verified contiguous source slice");
        const auto partial = index.selected_context_at_snapshot(binding, question);
        for (const auto& row : partial.at("context").at("bodies"))
            expect(row.at("role") == "selected", "the guard cannot extend a selected-only refresh read");
    }
}

void conditional_passage_checks(const fs::path& parent) {
    constexpr auto question = "When does packing an image buffer require allocating a larger array?";
    const std::string path = "src/encoder.cpp";
    const std::string condition = "    if (count > ARRAY_SIZE(local))\n"
                                  "        data = pool_malloc(count * sizeof(Pixel));\n";
    Fixture f(parent);
    std::string code = "void guide() {\n";
    for (int i = 0; i < 51; ++i)
        code += "    explain(\"pack_image: When does packing an image buffer require allocating a larger array?\");\n";
    code += "}\nvoid pack_image(int count) {\n";
    // Keep the comparison outside the ordinary declaration excerpt.
    for (int i = 0; i < 34; ++i) code += "    prepare_scratch_space();\n";
    code += condition + "}\n";
    f.write(path, code);
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    const auto contains = [&](const Json& context) {
        for (const auto& body : context.at("bodies")) {
            if (body.at("role") != "related" || body.value("target_symbol", "") != "pack_image") continue;
            const auto& text = body.at("text").get_ref<const std::string&>();
            if (text.find(condition) != text.npos && body.at("span_hash") == fnv1a64(text) &&
                text == code.substr(body.at("byte_start").get<std::size_t>(), text.size())) return true;
        }
        return false;
    };
    Json original;
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex index(binding, f.base / "cache");
        for (const auto& q : {std::string(question), std::string("pack_image: ") + question}) {
            const auto full = index.context_at_snapshot(binding, q);
            const auto selected = index.selected_context_at_snapshot(binding, q);
            expect(contains(full.at("context")) && !contains(selected.at("context")) &&
                   full.at("results")[0].at("candidates") == selected.at("results")[0].at("candidates") &&
                   full.at("context").at("relations").empty(),
                   "a checked input can reach its direct operation without reranking files or expanding refreshes");
            if (q == question) {
                if (pass) expect(original == full.at("context").at("bodies"), "restored condition evidence");
                original = full.at("context").at("bodies");
            }
        }
        for (const auto& q : {std::string("ship_image: ") + question,
                              std::string("pack_image: When does packing an image buffer not require allocating a larger array?"),
                              std::string("pack_image: When does packing an image require allocating a larger array in src/other.cpp?")})
            expect(!contains(index.context_at_snapshot(binding, q).at("context")),
                   "an explicit owner, exclusion or file scope cannot be ignored");
    }
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open condition tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const SourcePassageQuery words(db.get(), question, true, false);
    expect(words.branch_evidence(condition).uses_operand, "a checked count is a direct allocation input");
    for (auto other : {"data = pool_malloc(other);", "data = log(count);", "data = pool_malloc(count.total);",
                       "log(count); data = pool_malloc(count);", "data = copy(pool_malloc(count));",
                       "data = pool_malloc(other.count);", "data = pool_malloc(count());",
                       "data = pool_malloc(count->total);", "data = pool_malloc(count++);"})
        expect(!words.branch_evidence(std::string("if (count > ARRAY_SIZE(local)) ") + other).uses_operand,
               "the guarded operation must use the tested local, not a nested call or an unrelated value");
}

void named_condition_checks(const fs::path& parent, const std::string& label, bool typescript = false) {
    Fixture f(parent);
    f.options.profile.source_fact_extensions = {".cpp", ".ts"};
    const std::string path = typescript ? "src/packet.ts" : "src/packet.cpp";
    const std::string question = label + ": When does writing a packet require extra storage?";
    const std::string header = typescript ? "function " + label + "(i: number, n: number)" :
                                           "bool " + label + "(int i, int n)";
    const std::string function = header + " {\r\n    if (i < n) return false;\r\n    return true;\r\n}";
    std::string code = typescript ? "function manual() {\r\n" : "void manual() {\r\n";
    for (int i = 0; i < 45; ++i) code += "    explain(\"" + question + "\");\r\n";
    code += "}\r\n" + function + "\r\n";
    f.write(path, code);
    for (int i = 0; i < 7; ++i)
        f.write("src/peer" + std::to_string(i) + ".cpp", "void note() { explain(\"" + question + "\"); }\n");
    f.publish();
    auto binding = f.options;
    binding.generated_snapshot = GeneratedSnapshot::load(f.options);
    for (int pass = 0; pass < 2; ++pass) {
        SourceDiscoveryIndex index(binding, f.base / "cache");
        const auto full = index.context_at_snapshot(binding, question);
        const auto selected = index.selected_context_at_snapshot(binding, question);
        const auto& bodies = full.at("context").at("bodies");
        const auto& rows = full.at("results").front().at("candidates");
        const auto& extra = bodies.back();
        expect(rows.size() == 8 && rows == selected.at("results").front().at("candidates") &&
               selected.at("context").at("bodies").size() == 8 && bodies.size() == 9 &&
               extra.at("role") == "related" && extra.at("path") == path &&
               extra.at("target_symbol") == label && extra.at("text") == function &&
               extra.at("byte_start") == code.find(function) && extra.at("span_hash") == fnv1a64(function) &&
               full.at("context").at("relations").empty(),
               "a named compact function keeps all eight lexical slots even when it compares only local variables");
    }
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open compact owner tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const auto line = 1 + static_cast<int>(std::count(code.begin(), code.begin() + code.find(function), '\n'));
    BranchProbes hints;
    hints.requested_owner = label;
    hints.exact_owner = SourceVocabulary::Target{path, hints.requested_owner, line};
    const SourcePassageQuery words(raw, "When does writing a packet require extra storage?", true, false);
    const Json row{{"path", path}, {"byte_start", 0}, {"byte_end", 20}, {"role", "selected"},
                   {"source_content_hash", fnv1a64(code)}};
    const auto probe = [&](const std::string& source, DecisionBudget budget) {
        const std::array files{DecisionSource{path, source}};
        return decision_from_branches(binding, words, Json::array({row}), files, hints, budget);
    };
    expect(probe(code, {}) && !probe(code, {0}) && !probe(code, {64, function.size()}) &&
           !probe(code, {64, 65536, 0}), "the compact definition shares all three decision budgets");
    if (typescript)
        expect(!probe(code, {1}) && probe(code, {2}),
               "both function and component records must be checked before using the shared range");
    auto changed = code;
    changed[code.find("i < n")] = 'j';
    rejected([&] { (void)probe(changed, {}); }, "source-read-span-mismatch");
    hints.exact_owner->path = "src/unselected.cpp";
    expect(!probe(code, {}), "a named condition cannot admit another source");
}

void compact_owner_checks(const fs::path& parent) {
    for (const auto* label : {"reserve_cell", "reserveCell", "ReserveCell"}) named_condition_checks(parent, label);
    named_condition_checks(parent, "ReserveCell", true);
    sqlite3* raw = nullptr;
    expect(sqlite3_open(":memory:", &raw) == SQLITE_OK, "open name-only tokenizer");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const std::string path = "src/packet.cpp";
    const Json row{{"path", path}, {"byte_start", 0}, {"role", "selected"}};
    // The glossary has only the name for a simple function. Its published
    // syntax record, condition and returned value must supply the answer.
    Fixture compact(parent);
    const std::string fallback = "int parcel_slot(int id) {\n"
        "    if (id >= total) return empty_slot;\n    return value;\n}\n";
    const std::string wrapper = "int render() { return 0; }\n";
    const auto packet = wrapper + fallback;
    compact.write(path, packet);
    const std::string peer = "src/peer.cpp";
    compact.write(peer, fallback);
    const std::string dense = "src/catalog.cpp";
    std::string many;
    for (int i = 0; i < 9; ++i)
        many += "int parcel_slot_" + std::to_string(i) + "(int n) { return n; }\n";
    compact.write(dense, many);
    compact.publish();
    const std::map<std::string, std::string> sources{
        {path, fnv1a64(packet)}, {peer, fnv1a64(fallback)}, {dense, fnv1a64(many)}};
    SourceTerminology terms;
    terms.build(raw, compact.options, sources);
    expect(!terms.exact_declaration(raw, "parcel_slot"), "duplicate names cannot bind a label");
    std::size_t available = 64;
    expect(terms.declarations(compact.options, path, 2, 2, available).empty(),
           "this function must need the separate fact lookup");
    SourcePassageQuery question_words(raw, "Which parcel slot returns an empty value for a bad id?", true, false);
    SourcePreference plan;
    plan.owner_index = &terms;
    plan.passages = &question_words;
    const auto owners = terms.name_hints(question_words, std::array{path});
    expect(terms.name_hints(question_words, std::array{dense, peer}).owners.empty(),
           "nine unclassified names cannot supply an arbitrary subset or promote a secondary file");
    const auto select = [&](const std::string& source, DecisionBudget budget) {
        const std::array files{DecisionSource{path, source}};
        auto visible = row;
        visible["source_content_hash"] = fnv1a64(source);
        visible["byte_end"] = wrapper.size();
        visible["range_origin"] = "syntax-partition";
        return decision_in_functions(compact.options, plan, Json::array({visible}), files, owners, budget).detail;
    };
    const auto chosen = select(packet, {});
    expect(chosen && chosen->at("target_symbol") == "parcel_slot" && chosen->at("end_line") == 3 &&
           !select(packet, {0}) && !select(packet, {64, 65536, 0}),
           "the exact small body must contribute a verified decision within the shared budgets");
    auto stale = packet;
    stale[packet.find("total")] = 'x';
    rejected([&] { (void)select(stale, {}); }, "source-read-span-mismatch");

    const std::string check = "bool exportOrder(int parcel_weight) {\n"
                              "    if (parcel_weight > n) return false;\n    return true;\n}\n";
    const SourcePassageQuery export_words(raw, "When does exporting an order reject the parcel weight?", true, false);
    BranchProbes sites;
    sites.complement = true;
    export_words.predicate_score(check, path, SourcePassageQuery::PredicateScope::branches_only, &sites);
    const auto delegate = [&](const std::string& statement) {
        const auto main = "bool save() { int parcel_weight = 0; " + statement + " }\n";
        const auto source = main + check;
        Fixture wrapper_fixture(parent);
        wrapper_fixture.write(path, source);
        wrapper_fixture.publish();
        const std::array files{DecisionSource{path, source}};
        auto visible = row;
        visible["text"] = main;
        visible["byte_end"] = main.size();
        visible["source_content_hash"] = fnv1a64(source);
        auto probes = sites;
        for (auto& site : probes.sites) site.offset += main.size();
        DecisionBudget budget;
        return decision_from_branches(wrapper_fixture.options, export_words, Json::array({visible}), files, probes, budget);
    };
    expect(delegate("return exportOrder(parcel_weight);") && !delegate("return skip_exportOrder(parcel_weight);") &&
           !delegate("/* return exportOrder(parcel_weight); */ return false;"),
           "only the returned helper can corroborate a condition on fields already visible during setup");
}

void guard_probe_checks(const fs::path& parent) {
    // Put the comparison beyond both lexical windows. Repeated prose
    // must not outrank a verified match between a count and its bound.
    constexpr auto amount = "What limits the number of queued parcels?";
    constexpr auto cap = "Where is the cap on queued parcels checked?";
    constexpr auto check = "if (total > max_parcels) return -1;";
    for (int matches : {1, 2, 5}) {
        Fixture f(parent);
        std::string code = "void guide() {\n";
        for (int i = 0; i < 980; ++i)
            code += "    explain(\"What limits the number of queued parcels? Where is the cap on queued parcels checked?\");\n";
        code += "}\n";
        for (int i = 0; i < matches; ++i) {
            for (int j = 0; j < 90; ++j) code += "// padding line\n";
            code += "int accept" + std::to_string(i) + "(int total) {\n";
            // If a five-row match were silently truncated, its first
            // four rows would have exactly one plausible candidate.
            if (matches == 5 && i) code += "    if (other > max_parcels) return 0;\n";
            else code += "    " + std::string(check) + "\n";
            code += "    return 0;\n}\n";
        }
        f.write("src/queue.cpp", code);
        f.publish();
        auto binding = f.options;
        binding.generated_snapshot = GeneratedSnapshot::load(f.options);
        SourceDiscoveryIndex index(binding, f.base / "cache");
        for (const auto* question : {amount, cap, amount}) {
            const auto result = index.context_at_snapshot(binding, question);
            const auto& bodies = result.at("context").at("bodies");
            expect(bodies.size() == 2 && bodies.front().at("text").get_ref<const std::string&>().find("explain") != std::string::npos,
                   "a focused lookup preserves the leading fragment and file cap");
            const auto& detail = bodies.back();
            expect((detail.at("text").get_ref<const std::string&>().find(check) != std::string::npos) == (matches == 1),
                   "only a unique condition from a complete probe may replace a secondary fragment");
        }
    }
}

} // namespace

void guard_checks(const fs::path& parent) {
    guard_role_checks();
    guard_excerpt_checks(parent);
    guard_probe_checks(parent);
    conditional_passage_checks(parent);
    compact_owner_checks(parent);
}
} // namespace shin::context::discovery_test
