#pragma once

#include "source_concepts.h"
#include "source_behavior.h"
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace shin::context {

struct StatementCue;
struct BranchProbes;
enum class GuardEffect;
// A complete parenthesized if header, without the inline consequence.
std::string_view source_if_header(std::string_view line);

// The FTS5 token view is valid only for the callback. Use the index's
// built-in tokenizers directly so a query never needs a temporary FTS table.
class SourceTokenizer {
public:
    enum class Mode { literal, porter };
    SourceTokenizer(sqlite3* db, Mode mode);
    template<class Visitor>
    void each(std::string_view text, Visitor visit) const {
        const auto callback = [](void* context, int, const char* stem, int size, int begin, int end) noexcept {
            try {
                (*static_cast<Visitor*>(context))(std::string_view(stem, static_cast<std::size_t>(size)),
                    static_cast<std::size_t>(begin), static_cast<std::size_t>(end));
                return SQLITE_OK;
            } catch (...) { return SQLITE_NOMEM; }
        };
        scan(text, &visit, callback);
    }
private:
    using Callback = int (*)(void*, int, const char*, int, int, int);
    void scan(std::string_view text, void* visitor, Callback callback) const;
    fts5_tokenizer_v2* api = nullptr;
    std::unique_ptr<Fts5Tokenizer, void (*)(Fts5Tokenizer*)> instance{nullptr, nullptr};
};

// Ranking evidence only. A lexical match cannot establish a graph edge.
struct SourcePassageMatch {
    unsigned strength = 0;
    std::optional<std::size_t> header;
    std::size_t matched_words = 0;
};

// Names observed in the verified lexical window of a single file, never
// shared between readers or treated as resolved symbol relationships.
class PassageAliases {
public:
    void observe(std::string_view text);
    bool empty() const { return bindings.empty(); }
private:
    friend class SourcePassageQuery;
    std::map<std::string, std::string, std::less<>> bindings;
    bool overflow = false;
};

class SourcePassageQuery {
    friend class SourceTerminology;
public:
    SourcePassageQuery(sqlite3* database, std::string_view query, bool descriptive, bool conditional);
    bool active() const { return !phrases.empty(); }
    const SourceConcepts& concepts() const { return plan; }
    SourceConcepts::Support terms(std::string_view text) const;
    // Original stems survive even when literal identifiers disable expansion.
    std::uint64_t word_bits(std::string_view text) const;
    bool multi_operation(std::string_view question) const;
    std::optional<std::size_t> entry_key(std::string_view text) const;
    struct Evidence {
        int score = 0;
        std::optional<std::size_t> header;
    };
    Evidence support(std::string_view text, std::string_view path, const SourceConcepts::Ranking& ranking,
                     const PassageAliases* aliases, bool require_name) const;
    struct Detail { int strength = 0; std::size_t offset = 0; };
    Detail detail(std::string_view text, std::string_view neighbor, SourceConcepts::Support shown) const;
    SourcePassageMatch match(std::string_view text) const;
    bool seeks_statement() const { return statement_cue != nullptr; }
    bool local_condition() const;
    unsigned statement_score(std::string_view text, std::string_view path,
                             std::string_view preceding = {}) const;
    // Compare actual predicates across the lexical window before delivery.
    struct Predicate {
        std::array<int, 4> strength{};
        std::size_t offset = 0;
        bool tied = false;
        bool specific = false;
        bool parameter_pair = false;
        auto priority() const { return std::pair{specific, strength}; }
    };
    bool seeks_predicate() const { return predicate_question; }
    bool seeks_guard() const;
    struct GuardGoal {
        GuardEffect effect{};
        std::uint64_t actions = 0, operand = 0;
        bool member = false;
    };
    const GuardGoal& guard_goal() const { return goal; }
    bool allows_comparison(std::string_view condition) const;
    // A bounded lexical probe can nominate rows, never prove an operand.
    std::optional<std::string> guard_lookup(std::string_view inspected) const;
    bool has_guard_lookup() const { return count_subject || !range_start.empty(); }
    enum class PredicateScope { passage, guard, branches_only };
    Predicate predicate_score(std::string_view text, std::string_view path,
                              PredicateScope scope = PredicateScope::passage,
                              BranchProbes* probes = nullptr, std::size_t base = 0) const;
    struct BranchTerms {
        std::uint64_t direct = 0, short_names = 0;
        bool complete = true;
        std::uint64_t all() const { return direct | short_names; }
    };
    BranchTerms branch_terms(std::string_view code) const;
    struct BranchEvidence {
        BranchTerms operands;
        bool bound = false, clamp = false, updates_operand = false, uses_operand = false;
        int strength() const;
    };
    BranchEvidence branch_evidence(std::string_view statement) const;
    SourcePassageMatch reference(std::string_view text, std::string_view name, unsigned support,
                                 bool documented, std::string_view setup) const;
    bool scoped_operation() const;
    bool accepts_declaration_starts() const;
    bool requests_properties() const { return properties != 0; }
    bool eligible_owner(std::string_view name, BehaviorMask traits = 0) const;
    unsigned operation_owner(std::string_view name) const;
    const std::string& operation_expression() const;
    struct OperationHit {
        unsigned strength = 0;
        std::size_t begin = 0, end = 0;
    };
    OperationHit operation_match(std::string_view text, std::string_view path,
                                 std::string_view declaration = {}, bool start_only = false) const;
    bool describes_next_line(std::string_view text) const;
    bool matches_description(std::string_view text) const;
    unsigned explanation_score(std::string_view text) const;
    const std::string& caller_expression() const { return caller_names; }
    bool spells_caller(std::string_view name) const;
    bool has_constraint() const { return !constraint.empty(); }
    unsigned constraint_support(std::string_view title) const;
    // Contextual terminology is isolated from the primary query and graph.
    std::string association_expression(std::vector<unsigned char>& labels) const;
    struct AssociationHit {
        unsigned strength = 0;
        std::uint32_t topics = 0;
        bool supported = false;
        bool head_evidence = false;
        std::size_t tail = 0;
        std::size_t begin = 0, end = 0;
        std::string declaration;
        std::string diagnostic;
        std::vector<std::string> calls;
    };
    AssociationHit association_match(std::string_view text, bool fallback) const;
    bool has_operation() const { return operation != nullptr; }
private:
    struct Token { std::string stem; std::size_t begin, end; };
    std::vector<Token> tokenize(std::string_view text) const;
    std::uint32_t alias_groups(const PassageAliases& aliases, std::string_view code,
                               SourceConcepts::Support original) const;
    static std::string split_case(std::string_view text);
    struct OperationWords;
    void prepare_statement(std::string_view question, const std::vector<SourceConcepts::Word>& vocabulary);
    void prepare_guard_lookup(std::string_view question);
    bool count_comparison(std::string_view condition) const;
    bool parameter_pair(std::string_view prefix, std::string_view condition) const;
    std::uint32_t statement_arguments = 0, bound_names = 0;
    bool absence_condition = false;
    const StatementCue* statement_cue = nullptr;
    void prepare_operations(const std::vector<SourceConcepts::Word>& vocabulary, std::string_view question);
    const OperationWords* operation = nullptr;
    unsigned properties = 0;
    std::set<std::string, std::less<>> owner_stems;
    std::string focused_operation;
    std::vector<std::string> constraint;
    void prepare_associations(const std::vector<SourceConcepts::Word>& vocabulary);
    struct Association {
        std::uint32_t group;
        std::string spelling;
    };
    std::map<std::string, Association, std::less<>> related;
    std::string caller_names;
    std::string caller_question;
    std::uint32_t subjects = 0, modifiers = 0;
    bool guard_question = false;
    bool predicate_question = false;
    GuardGoal goal;
    std::uint32_t limit_terms = 0, main_terms = 0;
    std::uint32_t count_subject = 0;
    std::string count_expression;
    std::string_view range_start, range_end;
    bool remaining_limit = false;
    bool project_subject = false;
    SourceConcepts plan;
    std::span<const SourceConcepts::Word> leading_family;
    std::string object_stem;
    BehaviorMask behavior = 0;
    SourceTokenizer tokenizer;
    std::map<std::string, std::size_t, std::less<>> words;
    // IDs 0..63 are query stems. Separate uninterrupted runs so overlapping
    // pairs in different parts of a question cannot form a longer phrase.
    static constexpr std::uint8_t phrase_break = 64;
    std::vector<std::uint8_t> phrases;
    bool adjacent_words(std::size_t left, std::size_t right) const;
    bool descriptive_question = false;
    bool spells_compound(std::string_view name, std::size_t count) const;
};

}
