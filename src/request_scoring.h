#pragma once

#include "context_types.h"
#include <memory>

namespace shin::context {

// Bound once to the request's immutable spelling storage. Partial vocabularies
// may only be used for fields created and discarded by this request.
class FieldKeyPlan {
public:
    FieldKeyPlan() = default;
    FieldKeyPlan(const FieldKeyPlan&) = delete;
    FieldKeyPlan& operator=(const FieldKeyPlan&) = delete;
    bool enabled() const noexcept { return count_ != 0; }
    bool ascii_only() const noexcept { return ascii_only_; }
    std::vector<std::string> matching_terms(FieldMatchInput& field) const;
    const PreparedMatchTerm* shared_probe(const PreparedTermGroup& group, std::size_t index) const noexcept {
        if (index >= shared_probe_.size()) return nullptr;
        const auto slot = shared_probe_[index];
        return slot && slot <= group.size() ? &group[slot - 1] : nullptr;
    }
    static std::uint32_t possible_bytes(std::string_view text) noexcept;
    std::uint32_t required_bytes(std::size_t group) const noexcept {
        return group < required_.size() ? required_[group] : 0;
    }
    // A missing byte must rule out every group to discard the whole field.
    // Groups beyond the mask table always need the ordinary matcher.
    bool may_match_any(std::uint32_t mask) const noexcept {
        if (group_count_ > required_.size() || mask == ~std::uint32_t{0}) return true;
        for (std::size_t i = 0; i < group_count_; ++i)
            if ((mask & required_[i]) == required_[i]) return true;
        return false;
    }

private:
    friend class RequestScoring;
    friend class FieldScoreCache;
    std::vector<std::string> expand_mask(std::uint64_t mask) const;
    std::optional<std::uint64_t> term_mask(const std::vector<std::string>& terms) const;
    void bind(const PreparedTermGroups& groups);
    std::array<std::string_view, 64> keys_{};
    std::array<std::uint32_t, 64> required_{};
    std::array<unsigned char, 64> shared_probe_{};
    std::array<std::uint32_t, 129> initials_by_length_{};
    std::size_t count_ = 0, group_count_ = 0;
    bool pairs_ = false;
    bool ascii_only_ = true;
};

int score_field_group(FieldMatchInput& field, const PreparedTermGroups& groups,
                      std::size_t index, const FieldKeyPlan* plan = nullptr);

// A table belongs to one admitted RequestScoring. Only fresh, internal
// fields use it. No spelling is borrowed from the current source row.
class FieldScoreCache {
public:
    static constexpr std::size_t slots = 64, max_bytes = 96;
    FieldScoreCache(const FieldScoreCache&) = delete;
    FieldScoreCache& operator=(const FieldScoreCache&) = delete;
    int score(FieldMatchInput& field, std::size_t group);
    std::size_t probes() const { return probes_; }
    std::size_t hits() const { return hits_; }
private:
    friend class RequestScoring;
    FieldScoreCache(const PreparedTermGroups& groups, const FieldKeyPlan& plan)
        : groups_(groups), plan_(plan) {}
    enum class Kind : unsigned char { path, record_type, identifier };
    struct Entry {
        // Only known bits allow reads of the corresponding score. For
        // groups in prepares, restore the query's projected key set too.
        std::uint64_t known = 0;
        std::uint64_t prepares = 0;
        std::uint64_t vocabulary = 0;
        std::array<char, max_bytes> bytes;
        std::array<unsigned char, kMaxQueryGroups> scores;
        int weight;
        unsigned char size;
        Kind kind;
    };
    const PreparedTermGroups& groups_;
    const FieldKeyPlan& plan_;
    std::array<Entry, slots> entries_;
    std::size_t probes_ = 0, hits_ = 0;
};

MatchScore score_uncached(const SectionRow&, const PreparedTermGroups&, int,
                          std::vector<FieldMatchInput>*, const FieldKeyPlan*, FieldScoreCache* = nullptr);
MatchScore score_uncached(const FactRow&, const PreparedTermGroups&, int,
                          std::vector<FieldMatchInput>*, const FieldKeyPlan*, FieldScoreCache* = nullptr);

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
    // The last coverage pass can reuse earlier scores and the field
    // table without retaining new standalone source rows.
    MatchScore coverage_fact(const FactRow& row, const PreparedTermGroups& groups);
    Json metrics() const;

private:
    enum class Retention { remember, lookup_only };
    template<class Row> MatchScore score(const Row&, const PreparedTermGroups&, int,
                                        std::vector<FieldMatchInput>*, Retention = Retention::remember);
    PreparedTermGroups groups_;
    FieldKeyPlan key_plan_;
    std::unique_ptr<FieldScoreCache> field_scores_;
    std::size_t budget_, entry_limit_, retained_bytes_ = 0;
    std::size_t calls_ = 0, computed_ = 0, reused_ = 0, bypassed_ = 0;
    bool groups_admitted_ = false;
    std::map<SectionRow, MatchScore> sections_;
    std::map<FactRow, MatchScore> facts_;
};

} // namespace shin::context
