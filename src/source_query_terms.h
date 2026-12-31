#pragma once

#include "source_vocabulary.h"
#include "source_evidence.h"
#include "source_actions.h"
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace shin::context {
struct SourceGraph;
class SourcePassageQuery;
class SourceTerminology;
enum class SourceFocus { lexical, styles, documentation, components, named, tests, unit_tests, integration_tests, end_to_end_tests };
bool test_focus(SourceFocus focus);
int test_path_priority(SourceFocus focus, const std::string& path);
enum class UsageKind { jsx, shared_jsx, call, function_value, definition, callee, dependency, python_start, native_start,
                       http_entry, dispatch_step, member_opening };
enum class QuestionIntent { literal, lookup, definition, callers, callees, callback, implementation, direct_callers, imports, condition };
struct DeclarationTarget {
    std::string path;
    std::string symbol;
    int line;
    int end_line;
    std::size_t consumers;
    std::size_t sites;
    UsageKind usage = UsageKind::jsx;
    bool path_scoped = false;
    std::string opening_hash{};
};
struct CallAmbiguity {
    std::vector<DeclarationTarget> groups{};
    bool limited = false;
};
// A single inspected partition. The offset identifies a guard, not a
// declaration or a graph edge. Never retain a borrowed SQLite row here.
struct GuardHint {
    std::string path, content_hash, span_hash;
    std::size_t begin, end, offset;
};
// Request-local lookup keys only. An offset cannot supply source bytes,
// a declaration name or a graph relation.
struct BranchProbes {
    struct Site { std::string path; std::size_t offset; };
    static constexpr std::size_t limit = 8;
    std::vector<Site> sites;
    std::string requested_owner;
    std::optional<SourceVocabulary::Target> exact_owner;
    bool complement = false;
    int best = 0;
    bool overflow = false;
    void consider(std::string_view path, std::size_t offset, int strength);
};
inline bool call_owner_window(std::string_view origin) {
    return origin == "named-declaration-window" || origin == "path-scoped-call-owner";
}
bool source_implementation_candidate(const std::string& path);
bool source_documentation_path(std::string_view path);
struct SourcePreference {
    SourceFocus focus = SourceFocus::lexical;
    std::vector<DeclarationTarget> declarations;
    std::vector<std::string> anchors{};
    std::string target_file{};
    const SourcePassageQuery* passages = nullptr;
    const SourcePassageQuery* test_terms = nullptr;
    // Empty during selected-only refresh reads. Loading stays lazy.
    std::function<const SourceGraph&()> graph{};
    std::optional<SourceVocabulary::Target> terminology{};
    const SourceTerminology* owner_index = nullptr;
    const SourcePassageQuery* operations = nullptr;
    SourceActions actions{};
    CallAmbiguity call_ambiguity{};
    // Only full source requests can spend a related slot on a condition.
    bool collect_guard = false;
    // A full lexical window of prose can otherwise hide every code site.
    bool balance_code = false;
    // Explicit operation questions can refer to a family of identifiers.
    // This is lexical evidence only, never a symbol or dependency binding.
    std::string family{}, family_verb{};
    bool separate_owners = false;
    bool size_guard = false;
    // A condition can inspect the lexical window without changing file
    // selection, term expansion or the order of ordinary passages.
    const SourcePassageQuery* condition = nullptr;
    std::optional<GuardHint> guard{};
    BranchProbes branches{};
    std::string unbound_name{};
    bool prefers_files() const { return focus == SourceFocus::styles || focus == SourceFocus::documentation || test_focus(focus); }
    int file_priority(const std::string& path) const;
    bool prefers_path(std::string_view path) const;
};
SourceFocus source_query_focus(std::string_view query, const std::vector<std::string>& terms, bool incoming);
std::vector<DeclarationTarget> component_targets(const SourceGraph& graph, SourceFocus focus, std::string_view query,
                                               const std::vector<std::string>& terms, std::string_view file);
bool source_question_constraint(std::string_view question);
QuestionIntent source_question_intent(const std::vector<std::string>& words);
struct SourceOperationQuery {
    enum class Kind { approval, event_dispatch };
    Kind kind;
    std::vector<std::string> topics;
};

// Input is the bounded unicode61 vocabulary, not SQL or caller-provided FTS syntax.
// These are query hints, never authority, document coverage or evidence claims.
std::vector<std::string> source_query_terms(const std::vector<std::string>& distinct,
                                            const std::vector<std::string>& ordered);
std::vector<std::string> source_query_anchors(std::string_view query);
std::vector<std::string> source_query_compound_identifiers(std::string_view query);
// Descriptive queries prioritize file discovery within the existing span budget.
bool source_query_distinct_paths_first(const std::vector<std::string>& tokens);
bool source_query_workspace_configuration(const std::vector<std::string>& tokens);
std::optional<SourceOperationQuery> source_operation_query(const std::vector<std::string>& tokens);
bool source_fragment_matches_operation(const SourceOperationQuery& query, std::string_view text);
}
