#pragma once

#include "context_types.h"
#include "source_passage.h"
#include "source_query_terms.h"
#include "source_syntax.h"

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
    SourceQueryPlan(const RuntimeOptions& options, sqlite3* db, const std::string& query, SourceQuery parsed,
                    const SourceTerminology& terminology, const Graph& graph, bool allow_graph, bool has_jsx);
    SourceQueryPlan(const SourceQueryPlan&) = delete;
    SourceQueryPlan& operator=(const SourceQueryPlan&) = delete;
    void prepare_condition(sqlite3* db, const std::string& query);
    void prepare_context(sqlite3* db, const std::string& query, const SourceTerminology& terminology);
    bool seeks_http_dispatch(std::string_view question) const;
    void select_http_dispatch(const SourceGraph& graph, const std::vector<std::string>& files);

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
bool mapped_http_method(std::string_view header);
class BoundSourceReader;
// Reader-local syntax facts. A key is a canonical inventory path and two
// exact spellings in its freshly verified bytes. Never retain query strings,
// file contents, negative lookups or the result of a graph walk.
class PropertySites {
public:
    struct Entry {
        const std::string* path;
        JavaKeyWrite write;
        std::optional<std::pair<int, int>> peer;
    };
    Entry* lookup(const std::string& canonical, std::string_view verified,
                  std::string_view receiver, std::string_view key);
    void remember(const std::string& canonical, const std::vector<JavaKeyWrite>& sites);
private:
    std::array<Entry, 96> entries;
    std::size_t used = 0, next = 0;
};

// A scoped key in a question can nominate implementation text. This is
// independent of reference inventories and cannot create graph edges.
struct PropertyQuestion {
    // A routed read can run out of verification work. A changed or
    // untrusted source must still fail the entire query.
    using Read = std::function<std::optional<std::string>(const std::string&)>;
    std::string object, expanded, key;
    static std::optional<PropertyQuestion> parse(std::string_view question, const SourceQueryPlan& plan);
    std::string expression() const;
    std::optional<std::string_view> writer(std::string_view fragment) const;
    Json passages(PropertySites& sites, const std::string& path, std::string_view receiver,
                  const std::map<std::string, std::string>& sources, const SourceGraph& graph,
                  const Read& read_file, std::size_t slots) const;
};
void refine_call_examples(const SourceQueryPlan& plan, const SourceQueryPlan::Graph& graph,
                          std::string_view question, BoundSourceReader& reader, std::size_t max_bytes, Json& ranked);
} // namespace shin::context
