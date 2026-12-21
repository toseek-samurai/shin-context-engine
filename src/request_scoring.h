#pragma once

#include "context_types.h"

namespace shin::context {

// Bound once to the request's immutable spelling storage. Partial vocabularies
// may only be used for fields created and discarded by this request.
class FieldKeyPlan {
public:
    FieldKeyPlan() = default;
    FieldKeyPlan(const FieldKeyPlan&) = delete;
    FieldKeyPlan& operator=(const FieldKeyPlan&) = delete;
    bool enabled() const noexcept { return count_ != 0; }
    std::vector<std::string> matching_terms(FieldMatchInput& field) const;
    static std::uint32_t possible_bytes(std::string_view text) noexcept;
    std::uint32_t required_bytes(std::size_t group) const noexcept {
        return group < required_.size() ? required_[group] : 0;
    }

private:
    friend class RequestScoring;
    void bind(const PreparedTermGroups& groups);
    std::array<std::string_view, 64> keys_{};
    std::array<std::uint32_t, 64> required_{};
    std::array<std::uint32_t, 129> initials_by_length_{};
    std::size_t count_ = 0;
    bool pairs_ = false;
};

LexicalMatchKind field_match_kind(FieldMatchInput& field, const PreparedMatchTerm& term,
                                  const FieldKeyPlan* plan);
MatchScore score_uncached(const SectionRow&, const PreparedTermGroups&, int,
                          std::vector<FieldMatchInput>*, const FieldKeyPlan*);
MatchScore score_uncached(const FactRow&, const PreparedTermGroups&, int,
                          std::vector<FieldMatchInput>*, const FieldKeyPlan*);

// Reuse pure scoring work inside one query. Keys own every row field; changed
// text, authority, provenance or term aliases can never reuse another score.
// Capacity exhaustion falls through to the ordinary scorer, not partial search.
class RequestScoring {
public:
    explicit RequestScoring(const PreparedTermGroups& groups,
                            std::size_t budget = 4U * 1024U * 1024U,
                            std::size_t entry_limit = 1024);
    RequestScoring(const RequestScoring&) = delete;
    RequestScoring& operator=(const RequestScoring&) = delete;
    MatchScore section(const SectionRow& row, const PreparedTermGroups& groups,
                       int required, std::vector<FieldMatchInput>* fields);
    MatchScore fact(const FactRow& row, const PreparedTermGroups& groups,
                    int required, std::vector<FieldMatchInput>* fields);
    Json metrics() const;

private:
    template<class Row> MatchScore score(const Row&, const PreparedTermGroups&, int,
                                        std::vector<FieldMatchInput>*);
    PreparedTermGroups groups_;
    FieldKeyPlan key_plan_;
    std::size_t budget_, entry_limit_, retained_bytes_ = 0;
    std::size_t calls_ = 0, computed_ = 0, reused_ = 0, bypassed_ = 0;
    bool groups_admitted_ = false;
    std::map<SectionRow, MatchScore> sections_;
    std::map<FactRow, MatchScore> facts_;
};

} // namespace shin::context
