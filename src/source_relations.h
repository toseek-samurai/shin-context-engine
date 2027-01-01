#pragma once

#include "context_types.h"
#include "source_syntax.h"
#include <deque>
#include <span>
#include <tuple>

namespace shin::context {

inline constexpr std::string_view kPythonSymbolScope = "python-symbol:";
inline constexpr std::string_view kScriptLocalScope = "script-local:";
inline constexpr std::string_view kScriptExportScope = "script-export:";
inline std::string script_method_scope(const std::string& path, const std::string& owner, bool is_static) {
    return std::string(is_static ? "member:ts-static:" : "member:ts-instance:") + owner + ":" + path;
}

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
    int member_arity = 0;
    int csharp_type_flags = 0;
};

struct SourceReference {
    std::string scope;
    std::string path;
    std::string target_symbol;
    int line = 1;
    std::string kind = "source-reference";
    std::string source_symbol{};
    int source_start_line = 0;
    std::string target_class{};
    CallResolution call_resolution = CallResolution::direct;
    int member_arity = 0;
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

// Per-file observations only. Header visibility is joined against the
// current build declarations after both fresh and reused files are available.
struct NativeDirective {
    enum Kind { header, declaration, call, module, dependency, source, include_dir, unknown_include_dir };
    Kind kind;
    std::string name, value;
    int line = 0, end = 0;
};

struct SourceRelationInputs {
    std::vector<NativeDirective> native;
    std::vector<LinkRow> direct;
    std::vector<SourceBinding> bindings;
    std::vector<SourceReference> references;
    std::vector<JavaLocalCall> java_calls;
    std::vector<SourceImportCandidates> imports;
    std::vector<ScriptUse> script;
    std::vector<CppSite> cpp;
    // First is the declaring namespace. Further entries are explicit imports.
    std::vector<std::string> namespaces;
    // Intra-file handoff only. The resulting scoped references are cached.
    std::string retool_scope;
};

// Adapter inputs are structural observations, never compiler or runtime proof.
void bind_native_headers(const std::vector<std::string>& paths, const std::set<std::string>& indexed,
                         std::vector<SourceRelationInputs>& inputs);
void bind_cpp_calls(const std::vector<std::string>& paths, const std::set<std::string>& indexed,
                    std::vector<SourceRelationInputs>& inputs, std::span<const unsigned char> retained = {});
void inspect_build_links(const std::string& path, const std::string& content,
                         const SourceMembership& files, SourceRelationInputs& links);
std::vector<LinkRow> resolve_source_relations(
    std::vector<SourceRelationInputs> inputs,
    const std::set<std::string>& indexed_paths, std::span<const LinkRow> documents = {});

// Shared metadata for inspection and evidence. Most relations have no
// class or special dispatch, regardless of the number of distinct symbols.
struct GraphResolution {
    const std::string &range_origin, &reason;
    std::string target_class;
    CallResolution call;

    auto key() const { return std::tie(call, range_origin, reason, target_class); }
    bool operator<(const GraphResolution& other) const { return key() < other.key(); }
};

// These references borrow stable storage from a single immutable graph.
// Vertex numbers are local to this graph, never persisted or sent to clients.
struct GraphLink {
    static constexpr std::uint32_t absent = UINT32_MAX;
    const std::string &path, &kind, &text, &target, &status, &resolved_path;
    const std::string& source_symbol;
    const GraphResolution& resolution;
    int line, target_start_line, target_end_line, source_start_line;
    std::uint32_t owner = absent;
    std::uint32_t destination = absent;
};

// One immutable slice of SourceGraph::file_edges. Keep path keys in their
// original nodes so GraphLink references survive moves of the whole graph.
class FileEdges {
public:
    std::size_t size() const { return count_; }
    const std::uint32_t* begin() const { return first_; }
    const std::uint32_t* end() const { return count_ ? first_ + count_ : first_; }
    bool operator==(const FileEdges& other) const {
        return size() == other.size() && std::equal(begin(), end(), other.begin());
    }

private:
    friend class FileEdgeBuilder;
    const std::uint32_t* first_ = nullptr;
    std::uint32_t count_ = 0;
    std::uint32_t tail_ = GraphLink::absent;
};

struct SourceGraph {
    // Entries borrow path keys from these node-based containers. Moving
    // the whole graph transfers the nodes. Copying would alias another
    // graph's storage. Keep disconnected rows out of the adjacency maps.
    SourceGraph() = default;
    SourceGraph(const SourceGraph&) = delete;
    SourceGraph& operator=(const SourceGraph&) = delete;
    SourceGraph(SourceGraph&&) = default;
    SourceGraph& operator=(SourceGraph&&) = default;
    std::vector<std::uint32_t> file_edges;
    std::map<std::string, FileEdges> incoming;
    std::map<std::string, FileEdges> outgoing;
    std::set<std::string> disconnected_paths;
    // Stable across moves. Keep arbitrary display text and overflow labels
    // out of the shared dictionary. Appending never moves an earlier value.
    std::set<std::string> relation_labels;
    std::deque<std::string> relation_strings;
    std::set<GraphResolution> resolutions;
    std::vector<GraphLink> links;
    // Queries tolerate separators. Generation admission requires one
    // valid record per physical line, including in an already built graph.
    bool skipped_blank_row = false;
    // Offsets only. No duplicate path or spelling storage on the reader.
    std::vector<std::uint32_t> named_callers;
    // Also include unresolved calls. A narrow search window cannot prove
    // that a spoken caller name belongs to just one declaration.
    std::vector<std::uint32_t> calls_by_owner;
    // Outgoing edges for vertex v occupy [offsets[v], offsets[v+1]).
    // Keep unverified sites in the range so they still consume probe budget.
    std::vector<std::uint32_t> call_offsets;
    bool unique_call_owner(std::string_view name, std::string_view path, int line) const;
    std::size_t unresolved = 0;
    std::map<std::string, std::map<std::string, std::size_t>> resolution_issues;
};

Json symbol_chains(const SourceGraph& graph, const std::string& path, const std::string& symbol,
                   unsigned depth_limit, std::size_t& remaining, int declaration_line = 0,
                   bool include_test_witnesses = false);
struct CallPath {
    static constexpr unsigned max_hops = 4;
    static constexpr unsigned max_probes = 512;
    std::string status;
    std::vector<const GraphLink*> edges;
    Json candidates{};
    Json from_candidates{};
    Json to_candidates{};
};
struct CallEndpoint {
    std::string symbol;
    std::string path;
    int declaration_line = 0;
};
struct CallPathRequest {
    CallEndpoint from, to;
};
std::optional<CallPathRequest> call_path_request(std::string_view question);
// A qualified spelling must be confirmed against a bound declaration.
// nullopt means the declaration could not be verified within the budget.
using CallQualifier = std::function<std::optional<bool>(const CallEndpoint&, const std::string&, int)>;
CallPath static_call_path(const SourceGraph& graph, const CallPathRequest& request,
                          const CallQualifier& qualify = {});
SourceGraph load_source_graph(const RuntimeOptions& options);
std::shared_ptr<const SourceGraph> reader_source_graph(const RuntimeOptions& options);
bool source_relation_kind(std::string_view kind) noexcept;
bool named_source_relation_kind(std::string_view kind) noexcept;
bool function_reference_kind(std::string_view kind) noexcept;
bool script_site_kind(std::string_view kind) noexcept;
bool test_or_example(std::string_view path);
bool jsx_usage_site(const GraphLink& link) noexcept;

}  // namespace shin::context
