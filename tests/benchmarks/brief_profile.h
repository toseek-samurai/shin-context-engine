#pragma once

#include "context_types.h"

// Only the profiling executable recompiles the measured translation units.
// Charge nested work to its innermost phase, including fallback and retries.
namespace shin::context::experiment {

enum class Phase { candidates, owners, offsets, decode, score, selection, lifecycle, projection, exclusions, count };
inline constexpr std::array names{"candidates", "owners", "offsets", "decode", "score", "selection", "lifecycle", "projection", "exclusions"};
static_assert(names.size() == static_cast<std::size_t>(Phase::count));

struct PhaseSample {
    SteadyClock::duration duration{};
    std::size_t calls = 0;
};
inline thread_local std::array<PhaseSample, names.size()> samples;
inline thread_local Json plan_summary;
inline thread_local std::array<std::size_t, 5> candidate_strategies;
struct SourceFactWork {
    std::size_t considered = 0, admitted = 0, retained = 0;
};
inline thread_local SourceFactWork source_facts;
struct VocabularyWork {
    std::size_t input_fields = 0;
    std::size_t pruned_fields = 0;
    std::size_t projected_fields = 0;
    std::size_t full_fields = 0;
    std::size_t retained_keys = 0;
    std::size_t field_group_pairs = 0;
    std::size_t byte_mask_rejections = 0;
    std::size_t shared_probe_misses = 0;
    std::size_t skipped_terms = 0;
    std::size_t compact_positions = 0, compact_skipped = 0, compact_false_blocks = 0;
    std::size_t word_positions = 0, word_visited = 0, word_comparisons = 0;
    std::size_t length_matches = 0;
    std::size_t exact_probes = 0;
    std::size_t phrase_normalizations = 0;
};
inline thread_local VocabularyWork vocabulary;

// Capture the logical route without the question, terms or selected paths.
inline void record_brief_plan(const BriefResult& result) {
    const auto& plan = result.query_plan;
    plan_summary = {{"fallback", result.fallback_used}, {"routes", Json::array()},
                    {"candidate_row_visits", plan.value("candidate_row_visits", std::size_t{0})},
                    {"score_computations", plan.at("scoring_work").at("score_computations")},
                    {"score_reuses", plan.at("scoring_work").at("score_reuses")},
                    {"field_score_probes", plan.at("scoring_work").at("field_score_probes")},
                    {"field_score_reuses", plan.at("scoring_work").at("field_score_reuses")}};
    if (plan.contains("stages")) {
        for (const auto& stage : plan.at("stages"))
            plan_summary["routes"].push_back(stage.at("stage"));
    }
}

class Measure {
public:
    explicit Measure(Phase phase) : sample_(samples[static_cast<std::size_t>(phase)]),
                                    parent_(active_), start_(SteadyClock::now()) {
        active_ = this;
    }
    Measure(const Measure&) = delete;
    Measure& operator=(const Measure&) = delete;
    ~Measure() {
        const auto elapsed = SteadyClock::now() - start_;
        sample_.duration += elapsed - children_;
        ++sample_.calls;
        if (parent_) parent_->children_ += elapsed;
        active_ = parent_;
    }
private:
    inline static thread_local Measure* active_ = nullptr;
    PhaseSample& sample_;
    Measure* parent_;
    SteadyClock::time_point start_;
    SteadyClock::duration children_{};
};

} // namespace shin::context::experiment

#define SHIN_BRIEF_PHASE(name) \
    ::shin::context::experiment::Measure measure_##name(::shin::context::experiment::Phase::name)
