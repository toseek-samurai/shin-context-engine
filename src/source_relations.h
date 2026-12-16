#pragma once

#include "context_types.h"

namespace shin::context {

inline constexpr std::string_view kPythonSymbolScope = "python-symbol:";
inline constexpr std::string_view kJsxSymbolScope = "jsx-symbol:";

struct SourceBinding {
    std::string scope;
    std::string symbol;
    std::string declaration_path;
    std::string payload_path;
    int line = 1;
    int end_line = 0;
    std::string range_origin{};
    std::string declared_name{};
};

struct SourceReference {
    std::string scope;
    std::string path;
    std::string target_symbol;
    int line = 1;
    std::string kind = "source-reference";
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
};

// Adapter inputs are structural observations, never compiler or runtime proof.
std::vector<LinkRow> resolve_source_relations(
    const std::vector<SourceRelationInputs>& inputs,
    const std::set<std::string>& indexed_paths);

struct SourceGraph {
    std::vector<LinkRow> links;
    std::map<std::string, std::vector<std::size_t>> incoming;
    std::map<std::string, std::vector<std::size_t>> outgoing;
    std::size_t unresolved = 0;
};

SourceGraph load_source_graph(const RuntimeOptions& options);
bool source_relation_kind(std::string_view kind) noexcept;
bool named_source_relation_kind(std::string_view kind) noexcept;
bool jsx_usage_site(const LinkRow& link) noexcept;

}  // namespace shin::context
