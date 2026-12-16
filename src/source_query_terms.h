#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace shin::context {
struct SourceGraph;
bool mentions_identifier(std::string_view text, std::string_view name);
bool jsx_test_file(std::string_view path);
enum class SourceFocus { lexical, styles, documentation, components, named };
struct ComponentTarget {
    std::string path;
    std::string symbol;
    int line;
    int end_line;
    std::size_t consumers;
};
struct SourcePreference {
    SourceFocus focus = SourceFocus::lexical;
    std::vector<ComponentTarget> declarations;
    bool prefers_files() const { return focus == SourceFocus::styles || focus == SourceFocus::documentation; }
    bool prefers_path(std::string_view path) const;
};
SourceFocus source_query_focus(std::string_view query, const std::vector<std::string>& terms, bool incoming);
std::vector<ComponentTarget> component_targets(const SourceGraph& graph, SourceFocus focus, std::string_view query,
                                               const std::vector<std::string>& terms);

struct SourceOperationQuery {
    enum class Kind { approval, event_dispatch };
    Kind kind;
    std::vector<std::string> topics;
};

// Input is the bounded unicode61 vocabulary, not SQL or caller-provided FTS syntax.
// These are query hints, never authority, document coverage or evidence claims.
std::vector<std::string> source_query_terms(const std::vector<std::string>& tokens);
std::vector<std::string> source_query_compound_identifiers(std::string_view query);
// Descriptive queries prioritize file discovery within the existing span budget.
bool source_query_distinct_paths_first(const std::vector<std::string>& tokens);
bool source_query_incoming_references(const std::vector<std::string>& tokens);
bool source_query_workspace_configuration(const std::vector<std::string>& tokens);
std::optional<SourceOperationQuery> source_operation_query(const std::vector<std::string>& tokens);
bool source_fragment_matches_operation(const SourceOperationQuery& query, std::string_view text);
}
