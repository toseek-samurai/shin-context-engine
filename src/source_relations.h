#pragma once

#include "context_types.h"
#include "source_syntax.h"

namespace shin::context {

inline constexpr std::string_view kPythonSymbolScope = "python-symbol:";
inline constexpr std::string_view kScriptLocalScope = "script-local:";
inline constexpr std::string_view kScriptExportScope = "script-export:";

struct SourceBinding {
    std::string scope;
    std::string symbol;
    std::string declaration_path;
    std::string payload_path;
    int line = 1;
    int end_line = 0;
    std::string range_origin{};
    std::string declared_name{};
    int function_value = 0;
};

struct SourceReference {
    std::string scope;
    std::string path;
    std::string target_symbol;
    int line = 1;
    std::string kind = "source-reference";
    std::string source_symbol{};
    int source_start_line = 0;
};

struct SourceImportCandidates {
    std::string path;
    std::string target;
    std::vector<std::string> candidates;
    int line = 1;
};

// Record positive and negative lookups. In particular an added file can turn
// a previously unique Python import into an ambiguous one.
class SourceMembership {
public:
    using Observations = std::map<std::string, bool>;
    SourceMembership(const std::vector<std::string>& paths, Observations* observed = nullptr)
        : paths_(paths), observed_(observed) {}
    bool contains(const std::string& key) const {
        if (key.ends_with('/')) return false;
        return probe(key);
    }
    bool probe(const std::string& key) const {
        const auto it = std::lower_bound(paths_.begin(), paths_.end(), key);
        const bool present = it != paths_.end() && (key.ends_with('/') ? it->starts_with(key) : *it == key);
        if (observed_) observed_->insert_or_assign(key, present);
        return present;
    }
private:
    const std::vector<std::string>& paths_;
    Observations* observed_;
};

struct SourceRelationInputs {
    std::vector<LinkRow> direct;
    std::vector<SourceBinding> bindings;
    std::vector<SourceReference> references;
    std::vector<SourceImportCandidates> imports;
    std::vector<ScriptUse> script;
    // First is the declaring namespace. Further entries are explicit imports.
    std::vector<std::string> namespaces;
    // Intra-file handoff only. The resulting scoped references are cached.
    std::string retool_scope;
};

// Adapter inputs are structural observations, never compiler or runtime proof.
void inspect_build_links(const std::string& path, const std::string& content,
                         const SourceMembership& files, SourceRelationInputs& links);
std::vector<LinkRow> resolve_source_relations(
    const std::vector<SourceRelationInputs>& inputs,
    const std::set<std::string>& indexed_paths);

struct SourceGraph {
    std::vector<LinkRow> links;
    std::map<std::string, std::vector<std::size_t>> incoming;
    std::map<std::string, std::vector<std::size_t>> outgoing;
    // Offsets only. No duplicate path or spelling storage on the reader.
    std::vector<std::uint32_t> named_callers;
    std::size_t unresolved = 0;
    std::map<std::string, std::map<std::string, std::size_t>> resolution_issues;
};

Json symbol_chains(const SourceGraph& graph, const std::string& path, const std::string& symbol,
                   unsigned depth_limit, std::size_t& remaining, int declaration_line = 0);
SourceGraph load_source_graph(const RuntimeOptions& options);
std::shared_ptr<const SourceGraph> reader_source_graph(const RuntimeOptions& options);
bool source_relation_kind(std::string_view kind) noexcept;
bool named_source_relation_kind(std::string_view kind) noexcept;
bool function_reference_kind(std::string_view kind) noexcept;
bool script_site_kind(std::string_view kind) noexcept;
bool jsx_usage_site(const LinkRow& link) noexcept;

}  // namespace shin::context
