#pragma once

#include "context_types.h"
#include "source_relations.h"
#include "source_terminology.h"
#include "source_syntax.h"
#include <optional>

namespace shin::context {
struct SourcePreference;
class SourceActions;
struct BranchProbes;
class SourcePassageQuery;
enum class QuestionIntent;

// Refine only the leading file. The caller owns verification.
void refine_style_window(std::string_view question, const std::string& path, const std::string& content,
                         Json& row);

struct MemberQuestion {
    std::string owner;
    std::vector<std::string> names;
    static MemberQuestion parse(std::string_view question, const std::string& path, QuestionIntent intent);
    void refine(const RuntimeOptions& options, std::string_view question, const SourcePassageQuery& words,
                const std::string& masked, Json& ranked) const;
};

// Resolve a single directly asserted call in the already selected examples.
const GraphLink* asserted_implementation(const SourceGraph& graph, const Json& bodies, std::string_view query);

// Pair a selected script function with one of its own verified call sites.
// The graph and the selected bodies must outlive this request-local hint.
struct LocalFunction {
    const GraphLink* call;
    std::size_t selected;
    bool definition_shown;
    static std::optional<LocalFunction> find(const SourceGraph& graph, const Json& bodies,
                                             const SourcePreference& plan, std::string_view question);
    std::optional<Json> complement(const RuntimeOptions& options, const Json& body, const std::string& masked,
                                   const std::vector<std::size_t>& offsets) const;
};

struct ImplementationDetails {
    std::optional<Json> primary, companion;
};

struct RelatedLink {
    const GraphLink* link;
    bool incoming;
};

struct DecisionBudget {
    std::size_t records = 64;
    std::size_t bytes = 64 * 1024;
    unsigned probes = 8;
};

// A test name and a distant assertion can use two existing view slots.
// Only the verified test file and the current publication are inspected.
ImplementationDetails test_evidence(const RuntimeOptions& options, const SourcePassageQuery& words,
        std::string_view query, const Json& row, const std::string& text, DecisionBudget& budget);

struct DecisionSource {
    const std::string& path;
    const std::string& text;
};

std::optional<Json> named_invocation(const SourcePassageQuery& words, std::string_view question,
    const Json& bodies, const Json& lead, const std::string& text, DecisionBudget& budget,
    JavaInvocations::Binding file = {});

const std::string* python_operation_file(std::span<const std::string> seeds, std::string_view question,
                                        std::string_view target);
std::vector<Json> python_operation_details(const SourcePassageQuery& words, std::string_view question,
    const Json& bodies, const Json& lead, const std::string& text, DecisionBudget& budget, std::size_t slots,
    PythonStepCache::Binding file = {});

std::uint64_t requested_field_write(const SourcePassageQuery& words, std::uint64_t subject,
                                    std::string_view line, std::string_view code);
std::optional<Json> complementary_field_write(const RuntimeOptions& options, const SourcePreference& preference,
        const Json& bodies, std::span<const DecisionSource> files, DecisionBudget& budget);

std::optional<Json> nearby_check(const RuntimeOptions& options, const SourcePassageQuery& query,
                                 const Json& bodies, const std::string& text, DecisionBudget& budget);
std::optional<Json> native_check(const RuntimeOptions& options, const SourcePreference& preference,
        std::string_view question, const Json& bodies, std::span<const DecisionSource> files, DecisionBudget& budget);

struct DecisionMatch {
    std::optional<Json> detail;
    // Existing body containing both the comparison and the operation.
    std::optional<std::size_t> covered;
};

DecisionMatch decision_in_functions(const RuntimeOptions& options, const SourcePreference& preference,
        const Json& bodies, std::span<const DecisionSource> files, const SourceTerminology::NameHints& hints,
        DecisionBudget& budget);

std::optional<Json> decision_from_branches(const RuntimeOptions& options, const SourcePassageQuery& query,
        const Json& bodies, std::span<const DecisionSource> files, const BranchProbes& hints, DecisionBudget& budget);

// A selected file can be a better owner than the lexical lead. A resolved
// call can nominate the owner, but the syntax span must still be verified.
struct DecisionSite {
    std::size_t index = 0;
    // Borrowed from the current question or immutable terminology.
    std::string_view qualifier{}, method{};
    int owner_line = 0, owner_end = 0;
    bool inferred = false;
    static std::optional<DecisionSite> select(const SourcePreference& preference, std::string_view question,
        const Json& bodies, std::span<const RelatedLink> relations, std::size_t selected);
    std::optional<Json> excerpt(const RuntimeOptions& options, const SourcePreference& preference,
        std::string_view question, const Json& bodies, const std::string& text, DecisionBudget* shared = nullptr) const;
};

// A description can distinguish handlers within one verified selection.
struct HandlerDecision {
    std::size_t slot;
    Json detail;
    static std::optional<std::size_t> select(const SourcePreference& preference, const SourceGraph& graph,
                                             std::string_view question, const Json& ranked);
    static std::optional<HandlerDecision> find(const RuntimeOptions& options, const SourcePreference& preference,
        const SourceGraph& graph, std::string_view question, const Json& ranked, std::size_t index,
        const std::string& text);
};

// Request-local work on already verified files. A lexical window
// cannot supply a symbol binding or establish a relationship.
struct OperationWindows {
    static constexpr std::size_t max_bytes = 720;
    const SourcePassageQuery* words;
    const SourceActions* actions = nullptr;
    std::size_t remaining = 64 * 1024;
    std::vector<std::string> labels{};
    ImplementationDetails find(const std::string& path, std::string_view masked,
                               const Json* selected = nullptr);
    void observe(std::string_view excerpt);
    void refine_guide(Json& row, std::string_view masked);
};

// The first result and at most one independently supported description
// share one lookup budget. The selected source bytes are already verified.
class ImplementationSearch {
public:
    ImplementationSearch(const SourcePreference& preference, const Json& bodies, std::size_t selected_count);
    std::optional<std::size_t> description() const { return focus; }
    ImplementationDetails inspect(const RuntimeOptions& options, std::size_t index, std::string_view masked,
                                  const std::vector<std::size_t>& offsets);
private:
    const SourcePreference& preference;
    const Json& bodies;
    std::optional<std::size_t> focus;
    std::size_t remaining_records = 64, remaining_owners = 4;
};
}
