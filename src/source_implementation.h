#pragma once

#include "context_types.h"
#include "source_relations.h"
#include <optional>

namespace shin::context {
struct SourcePreference;
struct SourceRedaction;
class SourcePassageQuery;
enum class QuestionIntent;

// Refine only the leading file. The caller owns verification and redaction.
struct MemberQuestion {
    std::string owner;
    std::vector<std::string> names;
    static MemberQuestion parse(std::string_view question, const std::string& path, QuestionIntent intent);
    void refine(const RuntimeOptions& options, std::string_view question, const SourcePassageQuery& words,
                const std::string& masked, const SourceRedaction& redaction, Json& ranked) const;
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
                                   const SourceRedaction& redaction, const std::vector<std::size_t>& offsets) const;
};

struct ImplementationDetails {
    std::optional<Json> primary, companion;
};

// Request-local work on already verified, masked files. A lexical window
// cannot supply a symbol binding or establish a relationship.
struct OperationWindows {
    const SourcePassageQuery* words;
    std::size_t remaining = 64 * 1024;
    std::vector<std::string> labels{};
    ImplementationDetails find(const std::string& path, std::string_view masked,
                               const SourceRedaction& redaction, const Json* selected = nullptr);
    void observe(std::string_view excerpt);
    void refine_guide(Json& row, std::string_view masked, const SourceRedaction& redaction);
};

// The first result and at most one independently supported description
// share one lookup budget. The selected source bytes are already verified.
class ImplementationSearch {
public:
    ImplementationSearch(const SourcePreference& preference, const Json& bodies, std::size_t selected_count);
    std::optional<std::size_t> description() const { return focus; }
    ImplementationDetails inspect(const RuntimeOptions& options, std::size_t index, std::string_view masked,
                                  const SourceRedaction& redaction, const std::vector<std::size_t>& offsets);
private:
    const SourcePreference& preference;
    const Json& bodies;
    std::optional<std::size_t> focus;
    std::size_t remaining_records = 64, remaining_owners = 4;
};
}
