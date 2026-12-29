#include "context_internal.h"
#include "request_scoring.h"
#include <bit>
#include <utility>

namespace shin::context {

namespace {

struct PlannedEvidence {
    using Value = std::variant<ContextHit, FactHit>;

    explicit PlannedEvidence(ContextHit hit) : value(std::move(hit)) {}
    explicit PlannedEvidence(FactHit hit) : value(std::move(hit)) {}

    Value value;

    bool is_fact() const {
        return std::holds_alternative<FactHit>(value);
    }

    int score() const {
        return std::visit([](const auto& hit) { return hit.score; }, value);
    }

    const std::vector<int>& matched_groups() const {
        return std::visit([](const auto& hit) -> const std::vector<int>& {
            return hit.matched_group_indices;
        }, value);
    }

    int line() const {
        return std::visit([](const auto& hit) { return hit_line(hit); }, value);
    }

    std::string_view stable_id() const {
        return std::visit([](const auto& hit) -> std::string_view {
            using Hit = std::decay_t<decltype(hit)>;
            if constexpr (std::is_same_v<Hit, FactHit>) {
                return hit.fact.id;
            } else {
                return hit.section.anchor;
            }
        }, value);
    }

    std::pair<std::string_view, std::string_view> provenance() const {
        return std::visit([](const auto& hit) {
            using Hit = std::decay_t<decltype(hit)>;
            if constexpr (std::is_same_v<Hit, FactHit>) {
                return std::pair<std::string_view, std::string_view>{
                    hit.fact.evidence_kind, hit.fact.verification_level};
            } else {
                return std::pair<std::string_view, std::string_view>{
                    hit.section.evidence_kind, hit.section.verification_level};
            }
        }, value);
    }

private:
    static int hit_line(const ContextHit& hit) { return hit.section.line; }
    static int hit_line(const FactHit& hit) { return hit.fact.line; }
};

struct PlannedUnit {
    std::set<int> matched_groups;
    std::map<int, PlannedEvidence> best_evidence_by_group;
    std::map<std::string, PlannedEvidence> best_evidence_by_type;
    int best_score = 0;
};

struct CandidateGroup {
    int group_index = -1;
    CandidateRows rows;
};

std::size_t candidate_row_count(const CandidateRows& candidates) {
    return candidates.sections.size() + candidates.facts.size() + candidates.decisions.size() +
           candidates.contracts.size() + candidates.runbooks.size();
}

void merge_candidate_set(CandidateIds& target, const CandidateIds& source) {
    target.merge_sorted(source.begin(), source.end());
}

bool try_merge_candidate_group(CandidateRows& target, const CandidateRows& source) {
    CandidateRows merged = target;
    merge_candidate_set(merged.sections, source.sections);
    merge_candidate_set(merged.facts, source.facts);
    merge_candidate_set(merged.decisions, source.decisions);
    merge_candidate_set(merged.contracts, source.contracts);
    merge_candidate_set(merged.runbooks, source.runbooks);
    const std::size_t count = candidate_row_count(merged);
    if (count > kMaxIndexedCandidateRows) {
        return false;
    }
    merged.discovered_row_count = count;
    merged.term_index_coverage_complete = true;
    merged.from_terms_index = true;
    target = std::move(merged);
    return true;
}

auto planned_evidence_rank(int score, std::size_t groups, bool fact, int line,
                           std::string_view id,
                           std::pair<std::string_view, std::string_view> provenance) {
    return std::tuple(-score, -static_cast<int>(groups), !fact, line, id, provenance);
}

auto planned_evidence_rank(const PlannedEvidence& evidence) {
    return planned_evidence_rank(evidence.score(), evidence.matched_groups().size(), evidence.is_fact(),
                                 evidence.line(), evidence.stable_id(), evidence.provenance());
}

bool planned_evidence_better(const PlannedEvidence& left, const PlannedEvidence& right) {
    return planned_evidence_rank(left) < planned_evidence_rank(right);
}

std::string planned_evidence_type_key(const PlannedEvidence& evidence) {
    if (evidence.is_fact()) {
        const FactRow& fact = std::get<FactHit>(evidence.value).fact;
        return brief_fact_group(fact) + "\n" + fact.evidence_kind + "\n" + fact.verification_level;
    }
    const SectionRow& section = std::get<ContextHit>(evidence.value).section;
    return "sections\n" + section.evidence_kind + "\n" + section.verification_level;
}

bool section_cannot_improve_unit(const SectionRow& row, const PlannedUnit& unit,
                                 const PreparedTermGroups& groups, std::uint64_t possible_groups, int ordinary_required,
                                 bool include_near_complete) {
    const int count = std::popcount(possible_groups);
    // Ordinary/near-complete rows must remain available to final ranking and
    // fragment refinement, even when they cannot improve a unit representative.
    if (count == 0 || count >= ordinary_required ||
        (include_near_complete && ordinary_required >= 4 && count >= ordinary_required - 1)) return false;
    const auto type = unit.best_evidence_by_type.find(
        "sections\n" + row.evidence_kind + "\n" + row.verification_level);
    if (type == unit.best_evidence_by_type.end()) return false;
    const auto retained = planned_evidence_rank(type->second);
    auto worst = retained;
    for (auto mask = possible_groups; mask; mask &= mask - 1) {
        const auto group = unit.best_evidence_by_group.find(static_cast<int>(std::countr_zero(mask)));
        if (group == unit.best_evidence_by_group.end()) return false;
        worst = std::max(worst, planned_evidence_rank(group->second));
    }
    const auto cannot_win = [&](int bound) {
        return !(planned_evidence_rank(bound, static_cast<std::size_t>(count), false, row.line, row.anchor,
                    {row.evidence_kind, row.verification_level}) < worst);
    };
    // Use the exact tie order and an optimistic match count as well as the score.
    // Every possible group already has no worse evidence in this provenance unit.
    return cannot_win(section_match_upper_bound(row, static_cast<std::size_t>(count))) ||
           cannot_win(section_match_upper_bound(row, groups, possible_groups));
}

void retain_planned_evidence(PlannedUnit& document, PlannedEvidence&& evidence, bool preserve_row_ranking) {
    document.best_score = std::max(document.best_score, evidence.score());
    const auto& groups = evidence.matched_groups();
    document.matched_groups.insert(groups.begin(), groups.end());

    const auto keep = [](auto& table, const auto& key, auto&& candidate) {
        auto [it, inserted] = table.try_emplace(key, std::forward<decltype(candidate)>(candidate));
        if (!inserted && planned_evidence_better(candidate, it->second))
            it->second = std::forward<decltype(candidate)>(candidate);
    };
    // Section pruning consults both maps. The subsequent fact pass only
    // needs representatives for the selection route that will consume them.
    if (evidence.is_fact() && preserve_row_ranking) {
        const auto type = planned_evidence_type_key(evidence);
        keep(document.best_evidence_by_type, type, std::move(evidence));
        return;
    }
    if (!evidence.is_fact())
        keep(document.best_evidence_by_type, planned_evidence_type_key(evidence), evidence);

    if (groups.empty()) return;
    for (std::size_t i = 0; i + 1 < groups.size(); ++i)
        keep(document.best_evidence_by_group, groups[i], evidence);
    const int last = groups.back();
    keep(document.best_evidence_by_group, last, std::move(evidence));
}

int count_new_groups(const PlannedUnit& document, const std::set<int>& covered_groups) {
    return static_cast<int>(std::count_if(document.matched_groups.begin(), document.matched_groups.end(),
                                          [&](int group) {
                                              return covered_groups.find(group) == covered_groups.end();
                                          }));
}

bool better_at_equal_coverage(const RetrievalUnitKey& left_key, int left_score,
                              const RetrievalUnitKey& right_key, int right_score) {
    return left_score != right_score ? left_score > right_score : left_key < right_key;
}

bool planned_unit_better(const RetrievalUnitKey& left_key, const PlannedUnit& left,
                         const RetrievalUnitKey& right_key, const PlannedUnit& right,
                         const std::set<int>& covered_groups) {
    const int left_new = count_new_groups(left, covered_groups);
    const int right_new = count_new_groups(right, covered_groups);
    if (left_new != right_new) {
        return left_new > right_new;
    }
    if (left.matched_groups.size() != right.matched_groups.size()) {
        return left.matched_groups.size() > right.matched_groups.size();
    }
    return better_at_equal_coverage(left_key, left.best_score, right_key, right.best_score);
}

using PlannedUnits = std::map<RetrievalUnitKey, PlannedUnit>;

// A source fact is its own unit. For identical matched groups every round
// compares the same score and unit key, until one winner covers the entire
// group set. In K rounds at most K-1 other paths can have reached their
// per-file limit first. Keep the best unit on each of the best K paths.
// Document rows can gain coverage from later siblings and never enter here.
class SourceFactChoices {
public:
    SourceFactChoices(PlannedUnits& units, const std::set<std::string>& documents, std::size_t limit)
        : units_(units), documents_(documents), limit_(limit) {}

    PlannedUnit* admit(const FactRow& fact, const MatchScore& match) {
        // Bound auxiliary storage independently of how many different subsets
        // occur. Untracked sets take the exhaustive path, without dropping rows.
        if (limit_ > kMaxQueryGroups || match.matched_group_indices.size() > kMaxQueryGroups ||
            (by_groups_.size() >= kMaxQueryGroups && !by_groups_.contains(match.matched_group_indices)))
            return &units_[retrieval_unit_key(fact, documents_)];
        auto& choices = by_groups_[match.matched_group_indices];
        auto slot = std::find_if(choices.begin(), choices.end(), [&](auto it) {
            return it->first.path == fact.path;
        });
        if (slot == choices.end() && choices.size() == limit_) {
            slot = std::max_element(choices.begin(), choices.end(), [](auto a, auto b) {
                return better_at_equal_coverage(a->first, a->second.best_score, b->first, b->second.best_score);
            });
        }
        // Most rejected records need no serialized unit key or evidence copy.
        if (slot != choices.end()) {
            const auto& previous = **slot;
            if (match.total < previous.second.best_score ||
                (match.total == previous.second.best_score && fact.path > previous.first.path))
                return nullptr;
        }
        auto key = retrieval_unit_key(fact, documents_);
        if (slot != choices.end()) {
            const auto& previous = **slot;
            if (!better_at_equal_coverage(key, match.total, previous.first, previous.second.best_score)) return nullptr;
            units_.erase(*slot);
        }
        const auto winner = units_.try_emplace(std::move(key)).first;
        if (slot == choices.end()) choices.push_back(winner);
        else *slot = winner;
        return &winner->second;
    }
private:
    PlannedUnits& units_;
    const std::set<std::string>& documents_;
    std::size_t limit_;
    std::map<std::vector<int>, std::vector<PlannedUnits::iterator>> by_groups_;
};

std::optional<PlannedEvidence> representative_evidence(const PlannedUnit& document,
                                                        const std::set<int>& covered_groups) {
    std::optional<PlannedEvidence> best;
    for (const auto& [group_index, evidence] : document.best_evidence_by_group) {
        if (covered_groups.find(group_index) != covered_groups.end()) {
            continue;
        }
        if (!best.has_value() || planned_evidence_better(evidence, *best)) {
            best = evidence;
        }
    }
    if (best.has_value()) {
        return best;
    }
    for (const auto& [group_index, evidence] : document.best_evidence_by_group) {
        (void)group_index;
        if (!best.has_value() || planned_evidence_better(evidence, *best)) {
            best = evidence;
        }
    }
    return best;
}

void append_planned_section(BriefResult& result, ContextHit hit) {
    auto& retained = result.section_hits_by_doc[hit.section.path];
    if (std::none_of(retained.begin(), retained.end(), [&](const auto& previous) {
            return previous.section == hit.section;
        })) retained.push_back(std::move(hit));
}

void append_planned_fact(BriefResult& result, FactHit hit) {
    const std::string group = brief_fact_group(hit.fact);
    if (!result.seen_fact_keys.insert(hit.fact).second) return;
    if (group == "decisions") {
        result.decisions.push_back(std::move(hit));
    } else if (group == "contracts") {
        result.contracts.push_back(std::move(hit));
    } else if (group == "runbooks") {
        result.runbooks.push_back(std::move(hit));
    } else {
        result.facts.push_back(std::move(hit));
    }
}

void count_planned_fact_group(BriefResult& result, const FactRow& fact) {
    const std::string group = brief_fact_group(fact);
    if (group == "decisions") {
        ++result.matched_decisions;
    } else if (group == "contracts") {
        ++result.matched_contracts;
    } else if (group == "runbooks") {
        ++result.matched_runbooks;
    } else {
        ++result.matched_other_facts;
    }
}

// With one record per file, a short typed summary must not displace an allowed
// section representative of a more complete document unit. Keep the chosen
// unit's actual provenance; never lend its groups to the summary or source facts.
void prefer_complete_document_sections(BriefResult& result, const QueryRequest& request,
                                      const std::map<RetrievalUnitKey, PlannedUnit>& units) {
    if (request.per_doc_limit != 1 ||
        (!request.allowed_evidence_types.empty() &&
         std::find(request.allowed_evidence_types.begin(), request.allowed_evidence_types.end(), "section") ==
             request.allowed_evidence_types.end())) return;
    const auto redundant = [&](const FactHit& hit) {
        if (starts_with(hit.fact.source, "source-fact:") || hit.fact.source != hit.fact.path ||
            hit.fact.start_line != 1 || hit.fact.end_line != 1 || hit.fact.summary.empty()) return false;
        const auto key = retrieval_unit_key(hit.fact, result.planner_document_paths);
        if (!key.whole_document) return false;
        const auto own = units.find(key);
        if (own == units.end()) return false;
        const auto sections = result.section_hits_by_doc.find(key.path);
        if (sections == result.section_hits_by_doc.end()) return false;
        for (const auto& section : sections->second) {
            const auto section_key = retrieval_unit_key(section.section, result.planner_document_paths);
            if (section_key.status != key.status ||
                (section_key.authority_level == "history" && key.authority_level != "history")) continue;
            const auto selected = result.planner_unit_coverage.find(section_key);
            if (selected == result.planner_unit_coverage.end() || !section_key.whole_document ||
                selected->second.size() <= own->second.matched_groups.size()) continue;
            std::string_view summary = hit.fact.summary;
            if (summary.ends_with("...")) summary.remove_suffix(3);
            if (summary.empty() || section.section.indexed_text.find(summary) == std::string::npos) continue;
            if (std::includes(selected->second.begin(), selected->second.end(),
                              own->second.matched_groups.begin(), own->second.matched_groups.end())) return true;
        }
        return false;
    };
    for (auto* hits : {&result.decisions, &result.contracts, &result.runbooks, &result.facts}) {
        hits->erase(std::remove_if(hits->begin(), hits->end(), redundant), hits->end());
    }
}

}  // namespace

BriefResult collect_brief_from_index_document_coverage_plan(const RuntimeOptions& options,
                                                             const QueryRequest& request,
                                                             bool preserve_row_ranking,
                                                             int required_group_matches,
                                                             bool missing_documents_only,
                                                             const std::vector<CandidateRows>* prepared_groups,
                                                             const Json* manifest,
                                                             bool include_near_complete_sections,
                                                             int minimum_document_groups,
                                                             const CandidateRows* represented_rows) {
    BriefResult result;
    result.fallback_used = true;
    result.planner_attempted = true;
    result.query_planner_used = true;
    result.required_group_matches = 1;
    result.total_term_groups = strict_required_group_matches(request);
    if (request.prepared_term_groups.empty()) {
        return result;
    }
    result.planner_candidate_rows_by_group.resize(request.prepared_term_groups.size());
    result.planner_dispositions_by_group.resize(request.prepared_term_groups.size(), "no-postings");
    result.planner_selected_document_paths_by_group.resize(request.prepared_term_groups.size());

    std::vector<CandidateRows> group_rows =
        prepared_groups ? *prepared_groups :
        load_generated_query_group_candidates(options, request.prepared_term_groups);
    if (std::any_of(group_rows.begin(), group_rows.end(), [](const auto& group) {
            return !group.term_index_coverage_complete;
        })) {
        result.planner_rejection_reason = "document-postings-incomplete";
        return result;
    }
    const bool capped_group = std::any_of(group_rows.begin(), group_rows.end(), [](const auto& group) {
        return !group.from_terms_index;
    });
    CandidateRows candidates;
    if (preserve_row_ranking) {
        candidates = capped_group
            ? load_generated_query_candidates(options, request.prepared_term_groups, required_group_matches)
            : select_generated_group_candidates(group_rows, required_group_matches);
        if (!candidates.from_terms_index || !candidates.term_index_coverage_complete) {
            result.candidate_rows = candidates.discovered_row_count;
            result.planner_rejection_reason = candidates.term_index_coverage_complete
                ? "document-candidate-budget-exceeded" : "document-postings-incomplete";
            return result;
        }
    }
    const CandidateRows strict_candidates = candidates;
    const bool supplement_near = preserve_row_ranking && include_near_complete_sections &&
        required_group_matches >= 4;
    if (supplement_near) {
        auto near = capped_group
            ? load_generated_query_candidates(options, request.prepared_term_groups, required_group_matches - 1)
            : select_generated_group_candidates(group_rows, required_group_matches - 1);
        if (!near.from_terms_index || !near.term_index_coverage_complete) {
            result.candidate_rows = near.discovered_row_count;
            result.planner_rejection_reason = near.term_index_coverage_complete
                ? "document-candidate-budget-exceeded" : "document-postings-incomplete";
            return result;
        }
        candidates.sections = std::move(near.sections);
        candidates.discovered_row_count = candidate_row_count(candidates);
    }
    result.planner_document_paths = whole_document_paths(options, manifest);
    const std::size_t ordinary_candidate_count = candidate_row_count(strict_candidates);
    {
        const auto threshold = !preserve_row_ranking && capped_group ? 1 :
            std::max(minimum_document_groups,
                     supplement_near ? required_group_matches - 1 : required_group_matches);
        const auto* ordinary = missing_documents_only
            ? (represented_rows ? represented_rows : &strict_candidates) : nullptr;
        auto qualified = capped_group
            ? recover_document_coverage_candidates(options, request.prepared_term_groups, threshold,
                                                   result.planner_document_paths, ordinary)
            : filter_document_coverage_candidates(options, group_rows, threshold,
                                                  result.planner_document_paths, ordinary,
                                                  !preserve_row_ranking);
        if (!qualified.has_value()) {
            result.planner_rejection_reason = "document-postings-incomplete";
            return result;
        }
        // Partial documents can collectively answer a question even when no
        // single document reaches the ordinary threshold. Only narrow a sparse
        // plan when every originally available posting group stays represented.
        bool coverage_preserved = true;
        if (!preserve_row_ranking && !capped_group) {
            for (std::size_t group = 0; group < group_rows.size(); ++group) {
                if (group_rows[group].discovered_row_count > 0 &&
                    (*qualified)[group].discovered_row_count == 0) coverage_preserved = false;
            }
        }
        if (coverage_preserved) group_rows = std::move(*qualified);
        for (const auto& group : group_rows) {
            if (!group.from_terms_index) {
                result.candidate_rows = group.discovered_row_count;
                result.planner_rejection_reason = "document-candidate-budget-exceeded";
                return result;
            }
        }
    }
    std::vector<CandidateGroup> candidate_groups;
    candidate_groups.reserve(group_rows.size());
    for (std::size_t index = 0; index < group_rows.size(); ++index) {
        CandidateRows& rows = group_rows[index];
        result.planner_candidate_rows_by_group[index] = rows.discovered_row_count;
        if (rows.discovered_row_count > 0) {
            ++result.planner_candidate_groups;
        }
        if (!rows.from_terms_index || rows.discovered_row_count == 0) {
            if (rows.discovered_row_count > 0) {
                result.planner_dispositions_by_group[index] = "group-limit-exceeded";
            }
            continue;
        }
        result.planner_dispositions_by_group[index] = "pending";
        candidate_groups.push_back({static_cast<int>(index), std::move(rows)});
    }
    std::sort(candidate_groups.begin(), candidate_groups.end(),
              [](const CandidateGroup& left, const CandidateGroup& right) {
                  if (left.rows.discovered_row_count != right.rows.discovered_row_count) {
                      return left.rows.discovered_row_count < right.rows.discovered_row_count;
                  }
                  return left.group_index < right.group_index;
              });

    for (const CandidateGroup& group : candidate_groups) {
        if (try_merge_candidate_group(candidates, group.rows)) {
            ++result.planner_indexed_groups;
            result.planner_dispositions_by_group[static_cast<std::size_t>(group.group_index)] =
                "merged";
        } else {
            result.planner_dispositions_by_group[static_cast<std::size_t>(group.group_index)] =
                "union-limit-exceeded";
            result.planner_rejection_reason = "document-candidate-budget-exceeded";
            result.candidate_rows = candidates.discovered_row_count;
            return result;
        }
    }
    result.candidate_rows = candidates.discovered_row_count;
    result.candidate_index_used = candidates.from_terms_index;
    if (missing_documents_only && candidate_row_count(candidates) == ordinary_candidate_count) {
        result.planner_rejection_reason = "no-additional-document-candidates";
        return result;
    }
    if (!candidates.from_terms_index || candidates.discovered_row_count == 0) {
        return result;
    }

    // Complete postings provide a conservative row-level group superset.
    // Missing/capped groups and rows outside that proof use ordinary scoring.
    std::map<int, std::uint64_t> section_groups;
    const auto& groups = request.prepared_term_groups;
    // The scorer also accepts exact paths outside the posting vocabulary (e.g.
    // >128 bytes). Such a term or alias makes posting absence inconclusive.
    const bool posting_proof = !capped_group && groups.size() <= 64 &&
        std::all_of(groups.begin(), groups.end(), [](const auto& group) {
            return std::all_of(group.begin(), group.end(), [](const auto& term) {
                return index_term_has_signal(term.raw);
            });
        });
    if (posting_proof) {
        for (const auto& group : candidate_groups)
            for (const int row : group.rows.sections)
                if (candidates.sections.contains(row))
                    section_groups[row] |= std::uint64_t{1} << group.group_index;
    }
    std::size_t pruned_section_scores = 0;
    PlannedUnits units;
    std::set<RetrievalUnitKey> anchored_documents;
    std::vector<ContextHit> near_sections;
    for_each_generated_section_candidate(options, candidates,
                                         [&](int row, const SectionRow& section) {
        const auto unit = retrieval_unit_key(section, result.planner_document_paths);
        const auto possible = section_groups.find(row);
        const auto known = units.find(unit);
        if (unit.whole_document && possible != section_groups.end() && known != units.end() &&
            (!supplement_near || anchored_documents.contains(unit)) &&
            section_cannot_improve_unit(section, known->second, request.prepared_term_groups, possible->second,
                                        required_group_matches, include_near_complete_sections)) {
            ++pruned_section_scores;
            return;
        }
        MatchScore match = score_section_match(section, request.prepared_term_groups, 1, nullptr, request.scoring.get());
        if (match.total <= 0) {
            return;
        }
        ++result.matched_sections;
        ContextHit hit{section, match.total, match.components, match.matched_fields,
                       match.matched_group_indices, complete_brief_match_priority(result, match)};
        // Coverage planning supplements ordinary matches; it must not discard them.
        if (match.matched_group_indices.size() >=
                static_cast<std::size_t>(required_group_matches) ||
            (include_near_complete_sections && required_group_matches >= 4 &&
             match.matched_group_indices.size() >= static_cast<std::size_t>(required_group_matches - 1) &&
             section_has_non_body_query_match(section, request.prepared_term_groups, false))) {
            result.section_hits_by_doc[section.path].push_back(hit);
        }
        if (supplement_near && unit.whole_document) {
            if (section_has_non_body_query_match(section, request.prepared_term_groups, false))
                anchored_documents.insert(unit);
            if (match.matched_group_indices.size() == static_cast<std::size_t>(required_group_matches - 1))
                near_sections.push_back(hit);
        }
        retain_planned_evidence(units[unit], PlannedEvidence(std::move(hit)), preserve_row_ranking);
    });

    // A sibling heading can anchor a near-complete body in the same declared
    // document unit. Filename words alone and other provenance units cannot.
    for (auto& hit : near_sections) {
        if (anchored_documents.contains(retrieval_unit_key(hit.section, result.planner_document_paths)))
            append_planned_section(result, std::move(hit));
    }

    const int unit_limit = std::max(1, request.limit);
    SourceFactChoices choices(units, result.planner_document_paths, unit_limit);
    MatchedFacts matched_fact_keys;
    for_each_generated_fact_candidate(options, candidates, [&](const FactRow& fact, SnapshotFactRef ref) {
        // A row-preserving plan can precede another ranking pass. Document
        // facts can also be revisited when following lifecycle relations.
        const bool standalone = !preserve_row_ranking && starts_with(fact.source, "source-fact:");
        MatchScore match = standalone && request.scoring
            ? request.scoring->coverage_fact(fact, groups)
            : score_fact_match(fact, groups, 1, nullptr, request.scoring.get());
        if (match.total <= 0) return;
        if (!matched_fact_keys.insert(fact, ref)) {
            ++result.deduplicated_facts;
            return;
        }
        ++result.matched_facts;
        count_planned_fact_group(result, fact);
        const bool ordinary = match.matched_group_indices.size() >= static_cast<std::size_t>(required_group_matches);
        PlannedUnit* unit = nullptr;
        if (!ordinary && starts_with(fact.source, "source-fact:")) {
            // A standalone record below the row threshold can never qualify
            // through a document. It can still win a coverage-only round.
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
            ++experiment::source_facts.considered;
            const auto before = units.size();
#endif
            if (preserve_row_ranking) return;
            unit = choices.admit(fact, match);
            if (!unit) return;
#ifdef SHIN_EXPERIMENT_BRIEF_PROFILE
            ++experiment::source_facts.admitted;
            experiment::source_facts.retained += units.size() - before;
#endif
        } else {
            unit = &units[retrieval_unit_key(fact, result.planner_document_paths)];
        }
        const bool complete = complete_brief_match_priority(result, match);
        FactHit hit{fact, match.total, std::move(match.components), std::move(match.matched_fields),
                    std::move(match.matched_group_indices), complete};
        if (ordinary) append_planned_fact(result, hit);
        retain_planned_evidence(*unit, PlannedEvidence(std::move(hit)), preserve_row_ranking);
    });

    std::set<RetrievalUnitKey> selected_units;
    std::map<std::string, int> selected_per_path;
    std::set<int> covered_groups;
    if (preserve_row_ranking) {
        const auto minimum = static_cast<std::size_t>(required_group_matches);
        for (const auto& [unit, document] : units) {
            if (document.matched_groups.size() < minimum) continue;
            for (const auto& [type, evidence] : document.best_evidence_by_type) {
                (void)type;
                if (evidence.is_fact()) {
                    append_planned_fact(result, std::get<FactHit>(evidence.value));
                } else {
                    append_planned_section(result, std::get<ContextHit>(evidence.value));
                }
            }
            selected_units.insert(unit);
            result.planner_unit_coverage[unit] = document.matched_groups;
            for (const int group : document.matched_groups) {
                covered_groups.insert(group);
            }
        }
    }
    while (!preserve_row_ranking && static_cast<int>(selected_units.size()) < unit_limit) {
        auto best = units.end();
        for (auto current = units.begin(); current != units.end(); ++current) {
            if (selected_units.contains(current->first) ||
                selected_per_path[current->first.path] >= request.per_doc_limit ||
                count_new_groups(current->second, covered_groups) == 0) {
                continue;
            }
            if (best == units.end() ||
                planned_unit_better(current->first, current->second,
                                        best->first, best->second, covered_groups)) {
                best = current;
            }
        }
        if (best == units.end()) {
            break;
        }

        PlannedUnit& document = best->second;
        std::optional<PlannedEvidence> evidence = representative_evidence(document, covered_groups);
        if (!evidence.has_value()) {
            selected_units.insert(best->first);
            continue;
        }
        if (evidence->is_fact()) {
            FactHit hit = std::get<FactHit>(std::move(evidence->value));
            append_planned_fact(result, std::move(hit));
        } else {
            ContextHit hit = std::get<ContextHit>(std::move(evidence->value));
            append_planned_section(result, std::move(hit));
        }
        selected_units.insert(best->first);
        ++selected_per_path[best->first.path];
        result.planner_unit_coverage[best->first] = document.matched_groups;
        for (int group_index : document.matched_groups) {
            covered_groups.insert(group_index);
        }
    }

    prefer_complete_document_sections(result, request, units);
    std::sort(result.decisions.begin(), result.decisions.end(), fact_hit_better);
    std::sort(result.contracts.begin(), result.contracts.end(), fact_hit_better);
    std::sort(result.runbooks.begin(), result.runbooks.end(), fact_hit_better);
    std::sort(result.facts.begin(), result.facts.end(), fact_hit_better);
    result.planner_covered_groups = static_cast<int>(covered_groups.size());
    result.planner_selected_documents = 0;
    if (pruned_section_scores) result.query_plan["section_score_prunes"] = pruned_section_scores;
    return result;
}

void finalize_planner_unit_coverage(BriefExecution& execution) {
    auto& result = execution.retrieval;
    std::set<RetrievalUnitKey> returned_units;
    for (const auto& hit : execution.selection.sections)
        returned_units.insert(retrieval_unit_key(hit.section, result.planner_document_paths));
    for (const auto* hits : {&execution.selection.facts, &execution.selection.decisions,
                             &execution.selection.contracts, &execution.selection.runbooks}) {
        for (const auto& hit : *hits) returned_units.insert(retrieval_unit_key(hit.fact, result.planner_document_paths));
    }
    std::set<std::string> documents;
    result.planner_selected_document_paths_by_group.assign(execution.coverage.groups.size(), {});
    for (const auto& [unit, groups] : result.planner_unit_coverage) {
        if (!unit.whole_document || !returned_units.contains(unit)) continue;
        documents.insert(unit.path);
        for (const int group : groups) {
            result.planner_selected_document_paths_by_group.at(static_cast<std::size_t>(group)).insert(unit.path);
        }
    }
    result.planner_selected_documents = static_cast<int>(documents.size());
    int covered = 0;
    for (std::size_t group = 0; group < execution.coverage.groups.size(); ++group) {
        if (!execution.coverage.groups[group].returned_evidence_paths.empty() ||
            !result.planner_selected_document_paths_by_group[group].empty()) ++covered;
    }
    result.planner_covered_groups = covered;
}

}  // namespace shin::context
