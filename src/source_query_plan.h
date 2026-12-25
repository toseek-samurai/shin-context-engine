#pragma once

#include "context_types.h"
#include "source_passage.h"
#include "source_query_terms.h"

namespace shin::context {
struct SourceQuery {
    std::vector<std::string> terms;
    bool distinct_paths_first;
    std::optional<std::vector<std::string>> incoming_terms;
    bool workspace_configuration;
    std::optional<SourceOperationQuery> operation;
    SourceFocus focus;
    QuestionIntent intent;
};

// One decision per question, shared by ranking and final graph projection.
// A preference may point into this plan's passage query until delivery.
class SourceQueryPlan {
public:
    using Graph = std::function<const SourceGraph&()>;
    SourceQueryPlan(sqlite3* db, const std::string& query, SourceQuery parsed,
                    const SourceTerminology& terminology, const Graph& graph, bool allow_graph, bool has_jsx);
    SourceQueryPlan(const SourceQueryPlan&) = delete;
    SourceQueryPlan& operator=(const SourceQueryPlan&) = delete;
    void prepare_context(sqlite3* db, const std::string& query, const SourceTerminology& terminology);

    SourceQuery input;
    SourcePreference preference;
    QuestionIntent context_intent;
    // A constrained example may illustrate the leading question without
    // authorizing a caller count. Only the planner can grant that scope.
    bool allow_call_example = false;
private:
    std::optional<SourcePassageQuery> passage_query;
    bool deferred_condition = false;
};
class BoundSourceReader;
void refine_call_examples(const SourceQueryPlan& plan, const SourceQueryPlan::Graph& graph,
                          std::string_view question, BoundSourceReader& reader, std::size_t max_bytes, Json& ranked);
} // namespace shin::context
