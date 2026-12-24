#include "context_internal.h"
#include "generated_snapshot.h"

namespace {
using namespace shin::context;

Json run(const std::shared_ptr<const GeneratedSnapshot>& snapshot, const std::string& question) {
    const auto start = SteadyClock::now();
    RetrievalSession session(snapshot, false);
    const auto prepared = SteadyClock::now();
    const auto request = make_command_query_request(session.options().profile, {"--", question}, 4, 2);
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
    // Session open includes its own exclusion check. Count further checks
    // inside Brief separately without charging the opening check twice.
    experiment::samples = {};
    experiment::candidate_strategies = {};
    experiment::source_facts = {};
    experiment::vocabulary = {};
#endif
    const auto searching = SteadyClock::now();
    const auto answer = session.brief(request, BriefProjection::compact);
    const auto elapsed = elapsed_ms_since(start);
    const auto millis = [](SteadyClock::duration t) { return std::chrono::duration<double, std::milli>(t).count(); };
    const auto peak = process_peak_rss_bytes();
    Json result{{"snapshot", snapshot->id()}, {"total_ms", elapsed}, {"peak_rss_bytes", peak ? Json(peak) : Json(nullptr)},
                {"session_ms", millis(prepared - start)}, {"prepare_ms", millis(searching - prepared)},
                {"compact_hash", fnv1a64(answer.dump())}, {"evidence_count", answer.at("evidence").size()}};
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
    double remaining = elapsed - millis(searching - start);
    for (std::size_t i = 0; i < experiment::samples.size(); ++i) {
        const auto& sample = experiment::samples[i];
        const double ms = millis(sample.duration);
        result["phases"][experiment::names[i]] = {{"exclusive_ms", ms}, {"calls", sample.calls}};
        remaining -= ms;
    }
    result["other_ms"] = remaining;
    result["plan"] = std::move(experiment::plan_summary);
    const auto& facts = experiment::source_facts;
    result["source_fact_choices"] = {{"considered", facts.considered},
        {"admitted", facts.admitted}, {"retained", facts.retained}};
    const auto& [empty, single, probe, dense, sparse] = experiment::candidate_strategies;
    result["candidate_strategies"] = {{"empty", empty}, {"single", single}, {"probe", probe},
                                      {"dense", dense}, {"sparse", sparse}};
    const auto& work = experiment::vocabulary;
    result["vocabulary"] = {{"projected_fields", work.projected_fields},
                            {"full_fields", work.full_fields}, {"retained_keys", work.retained_keys}};
    result["field_work"] = {{"input_fields", work.input_fields}, {"pruned_fields", work.pruned_fields},
                            {"eligible_pairs", work.field_group_pairs},
                            {"byte_mask_rejections", work.byte_mask_rejections},
                            {"shared_probe_misses", work.shared_probe_misses},
                            {"skipped_terms", work.skipped_terms}};
    result["spelling_work"] = {{"compact_positions", work.compact_positions},
                               {"compact_skipped", work.compact_skipped},
                               {"compact_false_blocks", work.compact_false_blocks},
                               {"word_positions", work.word_positions},
                               {"word_visited", work.word_visited},
                               {"word_comparisons", work.word_comparisons}};
    result["key_work"] = {{"length_matches", work.length_matches}, {"exact_probes", work.exact_probes},
                          {"phrase_normalizations", work.phrase_normalizations}};
#endif
    return result;
}
} // namespace

int main(int argc, char** argv) try {
    using namespace shin::context;
    if (argc != 5) {
        std::cerr << "Usage: shin-brief-{bench,profile} ROOT OUTPUT PROFILE_DIR PROFILE < questions.txt\n";
        return 2;
    }
    RuntimeOptions options;
    options.root = fs::canonical(argv[1]);
    options.out_root = fs::canonical(argv[2]);
    options.profile_dir = fs::canonical(argv[3]);
    options.profile = make_profile(argv[4], options.profile_dir);
    const auto snapshot = GeneratedSnapshot::load(options);
    std::size_t count = 0;
    std::string question;
    while (std::getline(std::cin, question)) {
        if (!question.empty() && question.back() == '\r') question.pop_back();
        if (question.empty()) continue;
        auto result = run(snapshot, question);
        result["ordinal"] = ++count;
        std::cout << result.dump() << '\n';
    }
    return count && std::cin.eof() && std::cout ? 0 : 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
