#pragma once
#include "context_types.h"
#include "source_query_terms.h"
#include "source_syntax.h"

namespace shin::context {
struct SourceGraph;
struct CallPathRequest;
// Coordinates and names only. Canonical keys belong to the reader's
// immutable source map. The caller must verify the whole file first.
class CallOwners {
public:
    static constexpr std::size_t budget = 32 * 1024;
    CallOwners();
    ~CallOwners();
    enum class Match { miss, yes, no, ambiguous };
    Match lookup(const std::string& canonical, int line, std::string_view local, std::string_view qualified) const;
    void remember(const std::string& canonical, const SyntaxFacts& facts);
private:
    struct Directory;
    std::array<std::unique_ptr<Directory>, 8> entries;
    std::size_t next = 0;
};

struct SourceContextCache {
    static constexpr std::size_t budget = PythonStepCache::budget + CallOwners::budget + JavaInvocations::budget;
    PythonStepCache python;
    CallOwners owners;
    JavaInvocations invocations;
};
enum class SourceContextScope { selected, selected_with_omissions, with_relations };
// Called only inside the source provider's publication lock and live checks.
Json collect_source_context(const RuntimeOptions& options, const std::string& snapshot,
                            const Json& candidates, const std::map<std::string, std::string>& sources,
                            const std::optional<std::vector<std::string>>& incoming_terms = std::nullopt,
                            std::string_view query = {},
                            SourceContextScope scope = SourceContextScope::with_relations,
                            const SourceGraph* ranked_graph = nullptr,
                            QuestionIntent intent = QuestionIntent::lookup,
                            const SourcePreference* preference = nullptr,
                            const CallPathRequest* exact_path = nullptr,
                            SourceContextCache* cache = nullptr);
}
