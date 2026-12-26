#pragma once
#include "context_types.h"
#include "source_query_terms.h"

namespace shin::context {
struct SourceGraph;
struct CallPathRequest;
enum class SourceContextScope { selected, with_relations };
// Called only inside the source provider's publication lock and live checks.
Json collect_source_context(const RuntimeOptions& options, const std::string& snapshot,
                            const Json& candidates, const std::map<std::string, std::string>& sources,
                            const std::optional<std::vector<std::string>>& incoming_terms = std::nullopt,
                            std::string_view query = {},
                            SourceContextScope scope = SourceContextScope::with_relations,
                            const SourceGraph* ranked_graph = nullptr,
                            QuestionIntent intent = QuestionIntent::lookup,
                            const SourcePreference* preference = nullptr,
                            const CallPathRequest* exact_path = nullptr);
}
