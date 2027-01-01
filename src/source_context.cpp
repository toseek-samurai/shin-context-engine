#include "source_context.h"
#include "source_glossary.h"
#include "context_internal.h"
#include "source_read.h"
#include "source_relations.h"
#include "source_query_terms.h"
#include "source_implementation.h"
#include "source_passage.h"
#include "source_terminology.h"

#include <algorithm>
#include <bit>
#include <span>

namespace shin::context {

// Preserve all declarations capable of competing at a given line, including
// unqualified names and duplicates. A directory never stores a path result.
struct CallOwners::Directory {
    struct Site { int line; std::uint16_t begin; std::uint8_t length, local_length; };
    const std::string* canonical;
    std::array<Site, 128> sites;
    std::array<char, 3000> names;
    std::size_t count = 0, used = 0;

    bool append(int line, std::string_view local, std::string_view scope, std::string_view spelling) {
        const auto length = scope.size() + spelling.size();
        if (count == sites.size() || local.empty() || !spelling.ends_with(local) ||
            length > UINT8_MAX || length > names.size() - used) return false;
        const auto begin = used;
        for (auto part : {scope, spelling}) {
            std::copy(part.begin(), part.end(), names.data() + used);
            used += part.size();
        }
        sites[count++] = {line, static_cast<std::uint16_t>(begin), static_cast<std::uint8_t>(length),
                          static_cast<std::uint8_t>(local.size())};
        return true;
    }
};

CallOwners::CallOwners() {
    static_assert(sizeof(*this) + sizeof(Directory) * std::tuple_size_v<decltype(entries)> <= budget);
}
CallOwners::~CallOwners() = default;

CallOwners::Match CallOwners::lookup(const std::string& canonical, int line, std::string_view local,
                                     std::string_view qualified) const {
    for (const auto& entry : entries) {
        if (!entry || entry->canonical != &canonical) continue;
        const std::string_view names(entry->names.data(), entry->used);
        const Directory::Site* match = nullptr;
        for (const auto& site : std::span(entry->sites).first(entry->count)) {
            if (site.line != line || site.local_length != local.size() ||
                !names.substr(site.begin, site.length).ends_with(local)) continue;
            if (match) return Match::ambiguous;
            match = &site;
        }
        return match && names.substr(match->begin, match->length) == qualified ? Match::yes : Match::no;
    }
    return Match::miss;
}

namespace {
// Keep the parsed path and the bounded directory on the same ownership rules.
template<class Visitor>
bool visit_call_owners(const SyntaxFacts& facts, Visitor visit) {
    if (facts.language == "cpp") {
        // Only the independent call collector supplies these definitions.
        // The general declaration list may include parser recovery.
        for (const auto& row : facts.cpp)
            if ((row.kind == "definition" || row.kind == "static") &&
                !visit(row.line, row.name, row.scope, row.name)) return false;
    } else if (facts.complete) {
        for (const auto& row : facts.declarations)
            if ((row.kind == "function" || row.kind == "method" || row.kind == "arrow-function") &&
                !visit(row.start_line, row.name, std::string_view{},
                       row.qualified_name.empty() ? row.name : row.qualified_name)) return false;
    }
    return true;
}
} // namespace

void CallOwners::remember(const std::string& canonical, const SyntaxFacts& facts) {
    // The C++ collector commits only a finished walk, including when the
    // full syntax pass verified every gap as a default argument "= {}".
    // Never promote the file to complete or reuse its general declarations.
    if (facts.language == "cpp") {
        if (facts.cpp.empty()) return;
    } else if (!facts.complete || (facts.language != "ts" && facts.language != "java")) return;
    auto pending = std::make_unique<Directory>();
    pending->canonical = &canonical;
    const bool complete = visit_call_owners(facts, [&](int line, std::string_view local,
                                                       std::string_view scope, std::string_view spelling) {
        return pending->append(line, local, scope, spelling);
    });
    if (!complete || !pending->count) return;
    entries[next] = std::move(pending);
    next = (next + 1) % entries.size();
}

namespace {
constexpr std::size_t kContextBytes = 32 * 1024;
constexpr std::size_t kSerializedBodyBytes = 16 * 1024;
constexpr std::size_t kRelatedFileBytes = 4096;
constexpr std::size_t kRelatedBodies = 4;
constexpr std::size_t kDeclarationProbeRows = 64;
constexpr std::size_t kLinks = 16;
constexpr std::size_t kIncomingSites = 2;
constexpr std::size_t kSourceBytes = 4 * 1024 * 1024;

void require_context(bool condition) {
    if (!condition) throw CliError("source-context-binding", "source-context",
        "Source context could not preserve its bounded publication binding.", 1, false,
        "Use a current, complete source publication.");
}

// A description can match a use site better than its implementation.
// Only a single cross-file declaration reached from the leading excerpt
// can contribute an unnamed call. Repetition of that call is one target.
const GraphLink* leading_call(const SourceGraph& graph, const Json& body) {
    if (body.at("state") != "complete") return nullptr;
    const auto& path = body.at("path").get_ref<const std::string&>();
    constexpr std::size_t max_edges = 512;
    const auto edges = graph.outgoing.find(path);
    if (edges == graph.outgoing.end() || edges->second.size() > max_edges) return nullptr;
    const int first = body.at("start_line").get<int>();
    const int last = body.at("end_line").get<int>();
    const GraphLink* winner = nullptr;
    for (const auto index : edges->second) {
        const auto& edge = graph.links.at(index);
        if (edge.kind != "source-call" || edge.line < first || edge.line > last || edge.resolved_path == path)
            continue;
        if (edge.status != "resolved" || edge.resolution.range_origin != "syntax-declaration" ||
            edge.target_start_line <= 0 || edge.target_end_line < edge.target_start_line || edge.target.empty() ||
            !source_implementation_candidate(edge.resolved_path)) return nullptr;
        if (!winner) winner = &edge;
        else if (winner->resolved_path != edge.resolved_path || winner->target != edge.target ||
                 winner->target_start_line != edge.target_start_line || winner->target_end_line != edge.target_end_line)
            return nullptr;
    }
    return winner;
}

// An import resolves a file. A shared identifier can select evidence inside it
// without asserting that the graph resolved a call to that declaration.
std::optional<FactRow> matching_declaration(const RuntimeOptions& options, const GraphLink& link,
                                            const Json& bodies, std::string_view query) {
    auto probe = probe_generated_path(options, link.resolved_path, kDeclarationProbeRows);
    if (!probe.complete) return std::nullopt;
    std::optional<FactRow> match;
    for (auto& fact : probe.facts) {
        if (fact.range_origin != "syntax" || !fact.source.starts_with("source-fact:") ||
            fact.span_hash.empty() || !mentions_identifier(query, fact.symbol_name)) continue;
        const bool mentioned = std::any_of(bodies.begin(), bodies.end(), [&](const Json& body) {
            return body.at("role") == "selected" && body.at("path") == link.path &&
                   body.at("start_line").get<int>() <= link.line && link.line <= body.at("end_line").get<int>() &&
                   mentions_identifier(body.at("text").get_ref<const std::string&>(), fact.symbol_name);
        });
        if (!mentioned) continue;
        // Export and declaration records can describe the same physical span.
        if (match && (match->start_line != fact.start_line || match->end_line != fact.end_line ||
                      match->symbol_name != fact.symbol_name || match->span_hash != fact.span_hash)) return std::nullopt;
        match = std::move(fact);
    }
    return match;
}

// Only a unique, complete syntax range whose bytes still match can
// establish a continuation. A lexical hit by itself has no such authority.
std::optional<Json> implementation_continuation(const RuntimeOptions& options, const Json& row,
                                                const std::string& content, const SourcePassageQuery* partition) {
    const auto& path = row.at("path").get_ref<const std::string&>();
    const auto selected_end = row.at("byte_end").get<std::size_t>();
    const auto start = row.at("byte_start").get<std::size_t>();
    const auto header = row.at("start_line").get<int>();
    const auto first = row.at("end_line").get<std::size_t>() + 1;
    if (selected_end >= content.size() || !selected_end) return std::nullopt;
    // A syntax window may end at the last token before the line ending.
    // Skip only that terminator, never code on a partially selected line.
    auto begin = selected_end;
    if (content[begin - 1] != '\n') {
        if (content[begin] == '\r') ++begin;
        if (begin >= content.size() || content[begin] != '\n') return std::nullopt;
        ++begin;
    }
    if (begin == content.size()) return std::nullopt;

    // An unrelated declaration elsewhere in a dense file cannot compete
    // for this header. The name itself may follow a split return type.
    const auto probe = probe_fact_lines(options, path, header, row.at("end_line").get<int>(), kDeclarationProbeRows);
    if (!probe.complete) return std::nullopt;
    const FactRow* owner = nullptr;
    for (const auto& fact : probe.facts) {
        if (fact.range_origin != "syntax" || fact.start_line < 1 || fact.start_line > fact.line ||
            fact.line > fact.end_line ||
            !fact.source.starts_with("source-fact:") || fact.status != "active" ||
            fact.verification_level != "source-observed" || fact.symbol_name.empty() || fact.span_hash.empty()) continue;
        if (partition) {
            // A partition can end with a new function after an unrelated
            // tail. Only a unique callable crossing the boundary qualifies.
            if (fact.start_line < header || fact.end_line < static_cast<int>(first) ||
                (!fact.record_type.ends_with("-function") &&
                !fact.record_type.ends_with("-method"))) continue;
        } else if (fact.start_line != header && fact.line != header) continue;
        if (owner && (owner->start_line != fact.start_line || owner->end_line != fact.end_line ||
                      owner->span_hash != fact.span_hash || owner->symbol_name != fact.symbol_name)) return std::nullopt;
        owner = &fact;
    }
    if (!owner || owner->end_line < static_cast<int>(first) ||
        (partition && std::popcount(partition->word_bits(owner->symbol_name)) < 2)) return std::nullopt;
    const auto offsets = source_line_offsets(content);
    if (first > offsets.size() || begin != offsets[first - 1]) return std::nullopt;
    const auto name_begin = std::max(start, offsets.at(static_cast<std::size_t>(owner->line - 1)));
    const auto name_end = offsets.at(static_cast<std::size_t>(owner->line));
    if (!mentions_identifier(std::string_view(content).substr(name_begin, name_end - name_begin),
                             owner->symbol_name)) return std::nullopt;
    const auto last = static_cast<std::size_t>(owner->end_line);
    require_context(last <= offsets.size());
    const auto line_end = [&](std::size_t line) { return line == offsets.size() ? content.size() : offsets[line]; };
    const auto base = offsets.at(static_cast<std::size_t>(owner->start_line - 1));
    if (fnv1a64(std::string_view(content).substr(base, line_end(last) - base)) != owner->span_hash)
        throw_index_error("source-read-span-mismatch", "Selected declaration does not match its source bytes.", false);

    auto through = first - 1;
    while (through < last && line_end(through + 1) - begin <= 1024) ++through;
    if (through < first) return std::nullopt;
    const auto end = line_end(through);
    const auto text = std::string_view(content).substr(begin, end - begin);
    if (text.find_first_not_of(" \t\r\n") == text.npos) return std::nullopt;
    return Json{{"path", path}, {"source_content_hash", row.at("source_content_hash")}, {"span_hash", fnv1a64(text)},
                {"byte_start", begin}, {"byte_end", end}, {"start_line", first}, {"end_line", through},
                {"target_symbol", owner->symbol_name}, {"range_origin", "implementation-continuation"}};
}

// Facts locate declarations by physical line. A call and its declaration
// can share a line, so a clipped edge cannot prove the declaration is shown.
// Use the already verified bytes, including the boundaries outside the view.
bool shows_declaration(const RuntimeOptions& options, const Json& lead, std::string_view file,
                       std::string_view query) {
    const auto& path = lead.at("path").get_ref<const std::string&>();
    if (!source_program_path(path) || !source_implementation_candidate(path)) return false;
    const auto begin = lead.at("byte_start").get<std::size_t>();
    const auto end = lead.at("byte_end").get<std::size_t>();
    const auto first = lead.at("start_line").get<int>() + (begin && file[begin - 1] != '\n');
    const auto last = lead.at("end_line").get<int>() -
        (end < file.size() && file[end - 1] != '\n' && file[end] != '\n');
    if (first > last) return false;
    const auto probe = probe_fact_lines(options, path, first, last, 64);
    return probe.complete && std::any_of(probe.facts.begin(), probe.facts.end(), [&](const FactRow& fact) {
        if (!glossary_declaration(fact) || fact.symbol_name != query || fact.path != path ||
            fact.line < first || fact.line > last || !fact.source.starts_with("source-fact:") ||
            fact.span_hash.empty()) return false;
        auto line = file.substr(begin, end - begin);
        for (int i = lead.at("start_line").get<int>(); i < fact.line; ++i) {
            const auto lf = line.find('\n');
            if (lf == line.npos) return false;
            line.remove_prefix(lf + 1);
        }
        return mentions_identifier(line.substr(0, line.find('\n')), query);
    });
}

struct MaterializedSource {
    std::string text;
};

// A hint is just a locator in an already selected file. Recheck the
// indexed bytes before deriving the narrower, independently hashed detail.
std::optional<Json> guard_detail(const GuardHint& hint, const Json& bodies, const std::string& content) {
    const std::string_view text = content;
    require_context(hint.begin <= hint.offset && hint.offset < hint.end && hint.end <= text.size() &&
                    hint.end - hint.begin <= 1024 && fnv1a64(text.substr(hint.begin, hint.end - hint.begin)) == hint.span_hash);
    if (hint.offset && text[hint.offset - 1] != '\n') return {};
    // A condition and its immediate action usually fit in a few lines.
    // Leave room for the other files in the compact view.
    const auto start = hint.offset;
    auto end = start;
    for (int n = 0; n < 4 && end < hint.end; ++n) {
        const auto next = text.substr(end, hint.end - end).find('\n');
        if (next == text.npos && hint.end < text.size()) break;
        const auto pos = next == text.npos ? hint.end : end + next + 1;
        if (pos - start > 640 || std::any_of(bodies.begin(), bodies.end(), [&](const auto& other) {
                return other.at("path") == hint.path && other.at("byte_start") < pos && other.at("byte_end") > end;
            })) break;
        end = pos;
    }
    if (end == start) return {};
    const auto bytes = text.substr(start, end - start);
    const auto line = 1 + std::count(text.begin(), text.begin() + start, '\n');
    return Json{{"path", hint.path}, {"source_content_hash", hint.content_hash}, {"span_hash", fnv1a64(bytes)},
                {"byte_start", start}, {"byte_end", end}, {"start_line", line},
                {"end_line", line + std::count(bytes.begin(), bytes.end() - 1, '\n')},
                {"range_origin", "implementation-detail"}};
}

// Only after the graph and additional evidence have spent their budgets.
// Preserve the ranked locators and their line numbers. Each delivered body
// gets the hash and byte offsets of the actual verified excerpt it carries.
void complete_source_lines(Json& body, const Json& bodies, const MaterializedSource& file,
                           std::size_t& serialized) {
    const auto& path = body.at("path").get_ref<const std::string&>();
    if (body.at("state") != "complete" || !source_program_path(path)) return;
    const std::string_view src(file.text);
    const auto available = [&](std::size_t a, std::size_t b) {
        return src.substr(a, b - a).find_first_not_of(" \t\r\n") != src.npos &&
            std::none_of(bodies.begin(), bodies.end(), [&](const Json& other) {
                return other.at("path") == path && other.at("byte_start") < b && other.at("byte_end") > a;
            });
    };
    const auto start = body.at("byte_start").get<std::size_t>(), end = body.at("byte_end").get<std::size_t>();
    if (end - start >= 1024) return;
    const auto previous = start ? src.rfind('\n', start - 1) : src.npos;
    const auto next = src.find('\n', end - 1);
    const auto line_start = previous == src.npos ? 0 : previous + 1;
    const auto line_end = next == src.npos ? src.size() : next;
    auto left = start, right = end;
    const auto seen = src.substr(start, end - start);
    if (line_start < start && end - line_start <= 1024 &&
        seen.substr(0, seen.find('\n')).find_first_not_of(" \t\r") != seen.npos &&
        available(line_start, start)) left = line_start;
    if (end < line_end && line_end - left <= 1024 && available(end, line_end)) right = line_end;
    if (left == start && right == end) return;
    auto adjusted = body;
    const auto expanded = src.substr(left, right - left);
    adjusted["text"] = expanded;
    adjusted["byte_start"] = left;
    adjusted["byte_end"] = right;
    adjusted["span_hash"] = fnv1a64(expanded);
    const auto size = serialized - body.dump().size() + adjusted.dump().size();
    if (size <= kSerializedBodyBytes) {
        serialized = size;
        body = std::move(adjusted);
    }
}

// Use one source line per call plus the endpoint. Reject the entire path if
// any line cannot be shown, leaving the ordinary lexical results untouched.
bool materialize_path(const CallPath& trace, Json& context, const std::map<std::string, std::string>& sources,
                      const std::size_t& source_bytes, const auto& read_extra) {
    if (trace.status.empty()) return false;
    Json path{{"status", trace.status}, {"scope", "observed-static-calls"},
              {"runtime_reachability_proven", false}, {"max_hops", CallPath::max_hops},
              {"max_edge_probes", CallPath::max_probes}};
    if (trace.status == "ambiguous") {
        path["reason"] = "multiple-observed-declarations";
        path["examples"] = trace.candidates;
        if (!trace.from_candidates.is_null()) path["from_candidates"] = trace.from_candidates;
        if (!trace.to_candidates.is_null()) path["to_candidates"] = trace.to_candidates;
    }
    Json steps = Json::array(), windows = Json::array(), links = Json::array();
    const MaterializedSource* previous = nullptr;
    std::vector<std::size_t> offsets;
    const auto window = [&](const std::string& name, int line, bool terminal) {
        if (name.size() > 256 || line <= 0) return false;
        const auto* bound = read_extra(name);
        if (!bound) return false;
        const auto& file = *bound;
        if (previous != bound) {
            offsets = source_line_offsets(file.text);
            previous = bound;
        }
        if (static_cast<std::size_t>(line) > offsets.size()) return false;
        const auto text = source_physical_view(file.text, offsets, line, line);
        const auto start = offsets[line - 1], end = start + text.size();
        if (text.empty() || text.size() > 512) return false;
        windows.push_back({{"path", name}, {"start_line", line}, {"end_line", line},
            {"byte_start", start}, {"byte_end", end}, {"span_hash", fnv1a64(text)},
            {"source_content_hash", sources.at(name)}, {"state", "complete"}, {"role", "selected"},
            {"range_origin", terminal ? "call-path-target" : "call-path-site"},
            {"evidence_kind", "source-code"}, {"verification_level", "source-observed"}, {"text", text}});
        return true;
    };
    for (const auto* edge : trace.edges) {
        if (edge->target.size() > 128 || edge->source_symbol.size() > 128 ||
            !window(edge->path, edge->line, false)) break;
        steps.push_back({{"caller", edge->source_symbol}, {"callee", edge->target},
            {"source", windows.size()}, {"declaration_line", edge->source_start_line}});
        if (edge->resolution.call != CallResolution::direct)
            steps.back()["call_resolution"] = call_resolution_name(edge->resolution.call);
        links.push_back({{"direction", "outgoing"}, {"kind", edge->kind}, {"status", edge->status},
            {"source_path", edge->path}, {"source_line", edge->line}, {"source_symbol", edge->source_symbol},
            {"source_start_line", edge->source_start_line}, {"path", edge->resolved_path},
            {"target_path", edge->resolved_path}, {"target_symbol", edge->target},
            {"target_start_line", edge->target_start_line}, {"target_end_line", edge->target_end_line},
            {"target_range_origin", edge->resolution.range_origin}});
        if (edge->resolution.call != CallResolution::direct)
            links.back()["call_resolution"] = call_resolution_name(edge->resolution.call);
    }
    if (!trace.edges.empty()) {
        const auto& endpoint = *trace.edges.back();
        if (steps.size() == trace.edges.size() &&
            window(endpoint.resolved_path, endpoint.target_start_line, true) &&
            windows.dump().size() <= kSerializedBodyBytes && steps.dump().size() <= 2048) {
            path["steps"] = std::move(steps);
            path["target_source"] = windows.size();
            context["bodies"] = std::move(windows);
            context["relations"] = std::move(links);
            context["eligible_relations"] = trace.edges.size();
            context["relations_omitted"] = 0;
            context["omissions"] = Json::array();
            context["materialization_source_bytes"] = source_bytes;
            context["relation_scope"] = "observed-static-call-path";
            context["collection_complete"] = true;
            context["call_path"] = std::move(path);
            require_context(context.dump().size() <= kContextBytes);
            return true;
        }
        path["status"] = "evidence-unavailable";
    }
    context["call_path"] = std::move(path);
    return false;
}
}

Json collect_source_context(const RuntimeOptions& options, const std::string& snapshot,
                            const Json& ranked, const std::map<std::string, std::string>& sources,
                            const std::optional<std::vector<std::string>>& incoming_terms, std::string_view query,
                            SourceContextScope scope, const SourceGraph* ranked_graph, QuestionIntent intent,
                            const SourcePreference* preference, const CallPathRequest* exact_path,
                            SourceContextCache* cache) {
    require_context(ranked.is_array() && ranked.size() <= 8);
    Json context = {{"policy", "selected-source-and-declared-target-ranges-v5"},
        {"answer_complete", false}, {"compiler_semantics", false}, {"readiness_assessed", false},
        {"relation_scope", incoming_terms ? "selected-ranges-and-incoming-declared-references"
                                          : "resolved-declared-links-only; ambiguous-and-unresolved-not-expanded"},
        {"bodies", Json::array()}, {"relations", Json::array()}, {"omissions", Json::array()},
        {"relation_inventories", Json::array()}, {"eligible_relations", 0},
        {"limits", {{"max_serialized_bytes", kContextBytes}, {"max_related_files", kRelatedBodies},
                    {"max_related_bodies", kRelatedBodies},
                    {"max_related_file_bytes", kRelatedFileBytes}, {"max_relations", kLinks},
                    {"max_materialization_source_bytes", kSourceBytes}}}};
    std::map<std::string, MaterializedSource> contents;
    std::size_t source_bytes = 0;
    const auto file_budget = options.profile.source_fact_max_file_bytes > 0 ?
        std::min<std::size_t>(options.profile.source_fact_max_file_bytes, 2U * 1024U * 1024U) : 1024U * 1024U;
    BoundSourceReader files(options.root);
    const auto read = [&](const std::string& path) -> const MaterializedSource& {
        require_context(sources.contains(path));
        auto found = contents.find(path);
        if (found == contents.end()) {
            require_context(contents.size() < 12);
            auto content = files.read(path, sources.at(path), file_budget);
            require_context(content.size() <= kSourceBytes - source_bytes);
            source_bytes += content.size();
            found = contents.emplace(path, MaterializedSource{std::move(content)}).first;
        }
        return found->second;
    };
    const auto omit = [&](const std::string& path, const char* reason, const char* role) {
        context["omissions"].push_back({{"path", path}, {"reason", reason}, {"role", role}});
    };
    std::size_t serialized_bodies = 2; // array delimiters
    const auto append_body = [&](Json body, std::string_view text, const char* role) {
        body["text"] = text;
        body["role"] = role;
        body["evidence_kind"] = "source-code";
        body["verification_level"] = "source-observed";
        body["state"] = "complete";
        // Reserve space for bounded metadata; never clip an evidence body.
        const auto bytes = body.dump().size() + !context["bodies"].empty();
        if (serialized_bodies + bytes > kSerializedBodyBytes) {
            omit(body.at("path"), "serialized-body-budget", role);
            // Keep the exact missing declaration address, not its rejected text.
            // Otherwise a bounded follow-up cannot distinguish targets in a file.
            for (const char* key : {"start_line", "end_line", "target_symbol"})
                if (body.contains(key)) context["omissions"].back()[key] = body.at(key);
            return;
        }
        serialized_bodies += bytes;
        context["bodies"].push_back(std::move(body));
    };
    const bool selected_only = scope != SourceContextScope::with_relations;
    OperationWindows operations{!selected_only && !incoming_terms && preference &&
        intent == QuestionIntent::implementation ? preference->operations : nullptr,
        preference && preference->actions.active() ? &preference->actions : nullptr};
    const auto append_selection = [&](const Json& row, const MaterializedSource& file) {
        const auto left = row.at("byte_start").get<std::size_t>();
        const auto text = std::string_view(file.text).substr(left, row.at("byte_end").get<std::size_t>() - left);
        append_body(row, text, "selected");
    };
    std::vector<std::string> seeds;
    for (const auto& candidate : ranked) {
        const auto path = candidate.at("path").get<std::string>();
        const auto& file = read(path);
        const auto& content = file.text;
        const auto begin = candidate.at("byte_start").get<std::size_t>();
        const auto end = candidate.at("byte_end").get<std::size_t>();
        require_context(begin < end && end <= content.size() && end - begin <= 1024 &&
                        candidate.at("source_content_hash") == sources.at(path));
        const auto text = std::string_view(content).substr(begin, end - begin);
        // A trailing LF belongs to the line it terminates. Validate both
        // endpoints without a full line table on ordinary selections.
        const auto first = 1 + std::count(content.data(), content.data() + begin, '\n');
        const auto last = first + std::count(text.begin(), text.end() - 1, '\n');
        require_context(fnv1a64(text) == candidate.at("span_hash").get_ref<const std::string&>() &&
                        candidate.at("start_line") == first && candidate.at("end_line") == last);
        append_selection(candidate, file);
        if (std::find(seeds.begin(), seeds.end(), path) == seeds.end()) seeds.push_back(path);
    }
    if (selected_only) {
        context["policy"] = "verified-selected-spans";
        context["relation_scope"] = "not-assessed";
    }
    // Reuse the resolved publication graph, but select range-owned edges before
    // applying delivery limits. A file-wide inspect preview can omit these edges.
    auto inspection = [&]() -> RetrievalSession {
        if (options.generated_snapshot)
            return RetrievalSession(options.generated_snapshot, RetrievalSessionOpenMode::verified_snapshot);
        return RetrievalSession(options, RetrievalSessionOpenMode::verified_snapshot);
    }();
    require_context(inspection.freshness().snapshot_id == snapshot);
    const auto local_graph = ranked_graph ? nullptr : reader_source_graph(options);
    const auto& graph = ranked_graph ? *ranked_graph : *local_graph;
    const auto read_extra = [&](const std::string& name) -> const MaterializedSource* {
        if (!sources.contains(name)) return nullptr;
        const auto extra_limit = exact_path ? CallPath::max_hops + 1 : kRelatedBodies;
        if (!contents.contains(name) && (contents.size() - seeds.size() >= extra_limit ||
            (file_budget > kSourceBytes - source_bytes &&
             source_file_metadata(options.root / name, "read-source-metadata").byte_count > kSourceBytes - source_bytes)))
            return nullptr;
        return &read(name);
    };
    if (exact_path) {
        require_context(!selected_only && ranked.empty());
        std::map<std::string, SyntaxFacts> declarations;
        const auto qualify = [&](const CallEndpoint& endpoint, const std::string& file, int line) -> std::optional<bool> {
            auto name = std::string_view(endpoint.symbol);
            if (name.starts_with("::")) name.remove_prefix(2);
            const auto separator = name.find_last_of(".:");
            const auto local = separator == name.npos ? name : name.substr(separator + 1);
            const auto* source = read_extra(file);
            if (!source) return std::nullopt;
            const auto& canonical = sources.find(file)->first;
            if (cache) {
                const auto match = cache->owners.lookup(canonical, line, local, name);
                if (match == CallOwners::Match::ambiguous) return std::nullopt;
                if (match != CallOwners::Match::miss) return match == CallOwners::Match::yes;
            }
            auto found = declarations.find(file);
            if (found == declarations.end()) {
                found = declarations.try_emplace(file, inspect_source_syntax(source->text, file)).first;
                if (cache) cache->owners.remember(canonical, found->second);
            }
            const auto& facts = found->second;
            if (facts.language != "cpp" && !facts.complete) return std::nullopt;
            std::optional<bool> match;
            const auto unique = visit_call_owners(facts, [&](int at, std::string_view symbol,
                                                             std::string_view scope, std::string_view spelling) {
                if (at != line || symbol != local) return true;
                if (match) return false;
                match = name.starts_with(scope) && name.substr(scope.size()) == spelling;
                return true;
            });
            if (!unique) return std::nullopt;
            return match.value_or(false);
        };
        materialize_path(static_call_path(graph, *exact_path, qualify), context, sources, source_bytes, read_extra);
        return context;
    }
    // A verified definition and its local call outrank a lexical hint.
    // Resolve the pair only once, before an excerpt could displace it.
    const auto pair = !selected_only && !incoming_terms && intent == QuestionIntent::implementation && preference
        ? LocalFunction::find(graph, context.at("bodies"), *preference, query) : std::nullopt;
    Json refined;
    std::optional<Json> companion;
    DecisionBudget decisions;
    if (!selected_only && !incoming_terms && preference && preference->test_terms &&
        context.at("omissions").empty()) {
        std::set<std::string_view> inspected;
        for (std::size_t i = 0; i < ranked.size(); ++i) {
            const auto& row = ranked[i];
            const auto& path = row.at("path").get_ref<const std::string&>();
            if (!preference->file_priority(path) || !inspected.insert(path).second) continue;
            const auto match = test_evidence(options, *preference->test_terms, query, row,
                                             contents.at(path).text, decisions);
            if (!match.primary) continue;
            if (refined.is_null()) refined = ranked;
            refined[i].update(*match.primary);
            if (!companion && match.companion) {
                companion = match.companion;
                (*companion)["path"] = path;
                (*companion)["source_content_hash"] = sources.at(path);
            }
        }
    }
    if (!pair && operations.words && context.at("omissions").empty()) {
        const auto unique_path = [&](const Json& row) {
            return std::count_if(ranked.begin(), ranked.end(), [&](const auto& other) {
                return other.at("path") == row.at("path");
            }) == 1;
        };
        for (std::size_t i = 0; i < ranked.size(); ++i) {
            const auto& candidate = ranked.at(i);
            // A lexical name hit can point to a neighboring declaration
            // when the requested signature crosses a partition boundary.
            const auto origin = candidate.value("range_origin", "");
            const bool scoped_hint = operations.actions && operations.actions->scoped() &&
                origin == "implementation-window" && !candidate.contains("target_symbol");
            if ((origin != "syntax-partition" && !scoped_hint) ||
                context.at("bodies").at(i).at("state") != "complete") continue;
            const auto& path = candidate.at("path").get_ref<const std::string&>();
            // A second lexical match can already contain both requested
            // handlers. Refine the pair in place only if both precise
            // operations fit that same verified partition.
            std::size_t second = ranked.size();
            if (!unique_path(candidate)) {
                if (!preference->balance_code) continue;
                for (std::size_t j = 0; j < ranked.size(); ++j)
                    if (j != i && ranked[j].at("path") == path) { second = j; break; }
                if (second <= i || second == ranked.size() ||
                    ranked[second].value("range_origin", "") != "syntax-partition" ||
                    context.at("bodies").at(second).at("state") != "complete") continue;
            }
            const auto& file = contents.at(path);
            auto match = operations.find(path, file.text, &candidate);
            if (!match.primary) continue;
            if (second != ranked.size()) {
                const auto& part = ranked[second];
                const auto covered = [&](const Json& span) {
                    return part.at("byte_start") <= span.at("byte_start") && part.at("byte_end") >= span.at("byte_end");
                };
                if (!match.companion || !covered(*match.primary) || !covered(*match.companion)) continue;
            }
            if (refined.is_null()) refined = ranked;
            const auto observe = [&](const Json& part) {
                const auto left = part.at("byte_start").get<std::size_t>();
                operations.observe(std::string_view(file.text).substr(left, part.at("byte_end").get<std::size_t>() - left));
            };
            refined.at(i).update(*match.primary);
            observe(*match.primary);
            if (second != ranked.size()) {
                observe(*match.companion);
                refined.at(second).update(*match.companion);
            } else if (!companion && match.companion) {
                observe(*match.companion);
                companion = std::move(match.companion);
                (*companion)["path"] = path;
                (*companion)["source_content_hash"] = sources.at(path);
            }
        }
        if (operations.labels.size() >= 2)
            for (auto& row : refined)
                if (unique_path(row))
                    operations.refine_guide(row, contents.at(row.at("path").get_ref<const std::string&>()).text);
    }
    bool handler = false;
    if (!pair && refined.is_null() && !selected_only && !incoming_terms && preference &&
        intent == QuestionIntent::implementation && !ranked.empty() && context.at("omissions").empty()) {
        if (const auto index = HandlerDecision::select(*preference, graph, query, ranked)) {
            const auto& file = contents.at(ranked.at(*index).at("path").get_ref<const std::string&>());
            if (auto match = HandlerDecision::find(options, *preference, graph, query, ranked, *index, file.text)) {
                refined = ranked;
                refined.at(match->slot).update(match->detail);
                handler = true;
            }
        }
    }
    // Reprice the actual selected bytes under the original limit.
    // Graph traversal below must use these same intervals.
    if (!refined.is_null()) {
        context["bodies"].clear();
        serialized_bodies = 2;
        for (const auto& row : refined)
            append_selection(row, contents.at(row.at("path").get_ref<const std::string&>()));
    }
    const auto& candidates = refined.is_null() ? ranked : refined;
    std::vector<RelatedLink> retained;
    std::size_t incoming_count = 0;
    const bool function_values = intent == QuestionIntent::callback;
    const auto names_target = [&](const GraphLink& link) {
        if (link.target_start_line <= 0) return false;
        const auto separator = link.target.find_last_of(".:");
        auto name = separator == std::string::npos ? link.target : link.target.substr(separator + 1);
        std::transform(name.begin(), name.end(), name.begin(), ascii_lower);
        return std::find(incoming_terms->begin(), incoming_terms->end(), name) != incoming_terms->end();
    };
    const auto retain = [&](const GraphLink& link, bool incoming) {
        context["relations"].push_back({{"direction", incoming ? "incoming" : "outgoing"},
            {"path", incoming ? link.path : link.resolved_path},
            {"source_path", link.path}, {"source_line", link.line}, {"target_path", link.resolved_path},
            {"kind", link.kind}, {"status", link.status}});
        if (!link.source_symbol.empty()) {
            context["relations"].back()["source_symbol"] = link.source_symbol;
            context["relations"].back()["source_start_line"] = link.source_start_line;
        }
        if (link.target_start_line > 0) {
            auto& edge = context["relations"].back();
            edge["target_start_line"] = link.target_start_line;
            edge["target_end_line"] = link.target_end_line;
            edge["target_range_origin"] = link.resolution.range_origin;
            edge["target_symbol"] = link.target;
        }
        retained.push_back({&link, incoming});
    };
    const auto select_relations = [&](const std::string& seed, bool incoming) {
        if (incoming && preference && !preference->target_file.empty() && preference->target_file != seed) return;
        const auto& adjacency = incoming ? graph.incoming : graph.outgoing;
        const auto edges = adjacency.find(seed);
        if (edges == adjacency.end()) return;
        std::size_t total = 0, returned = 0;
        const auto owner = std::find_if(candidates.begin(), candidates.end(), [&](const Json& row) {
            return row.at("path") == seed && (row.contains("jsx_consumer_files") || row.contains("caller_files") ||
                                                 row.contains("function_value_files"));
        });
        if (intent == QuestionIntent::direct_callers && owner == candidates.end()) return;
        const bool named_target = incoming && owner == candidates.end() && std::any_of(edges->second.begin(), edges->second.end(),
            [&](std::size_t index) { return names_target(graph.links.at(index)); });
        std::set<std::string_view> site_consumers;
        const auto select_edge = [&](std::size_t index) {
            const auto& link = graph.links.at(index);
            if (!source_relation_kind(link.kind)) return;
            if (intent == QuestionIntent::imports && (link.kind != "source-import" || !names_target(link))) return;
            if (intent == QuestionIntent::literal && script_site_kind(link.kind)) return;
            const bool direct_callee = !incoming && intent == QuestionIntent::callees && !selected_only;
            if (direct_callee && (link.kind != "source-call" || link.source_symbol.empty() ||
                !std::any_of(candidates.begin(), candidates.end(), [&](const Json& row) {
                    return row.at("path") == seed && call_owner_window(row.at("range_origin").get_ref<const std::string&>()) &&
                        row.at("target_symbol") == link.source_symbol && row.at("start_line") == link.source_start_line;
                }))) return;
            if (!direct_callee && !incoming && script_site_kind(link.kind) && (link.path == link.resolved_path ||
                ((function_reference_kind(link.kind) || link.kind == "source-construct") &&
                 !mentions_identifier(query, link.target)))) return;
            // Incoming references must point to a declaration. A name in the
            // question selects that declaration even if a neighboring source
            // range ranked above it.
            if (incoming && link.target_start_line <= 0) return;
            // A lexical hit in a file does not resolve an ambiguous call or
            // callback. Only a bound declaration can supply those examples.
            if (incoming && owner == candidates.end() &&
                (link.kind == "source-call" || function_reference_kind(link.kind))) return;
            if (incoming && function_values && !function_reference_kind(link.kind)) return;
            if (incoming && owner != candidates.end() &&
                (owner->at("target_symbol") != link.target ||
                 owner->at("start_line") != link.target_start_line ||
                 (owner->value("cross_file_only", false) && link.path == seed) ||
                 (owner->contains("function_value_files") ? !function_reference_kind(link.kind) :
                  owner->contains("caller_files") ? link.kind != "source-call" : !jsx_usage_site(link)))) return;
            // An outgoing import already offers a named declaration probe.
            // Do not spend the body budget on every other call in a fragment.
            if (!direct_callee && !incoming && link.kind == "source-call" && !mentions_identifier(query, link.target)) return;
            const int first = incoming ? link.target_start_line : link.line;
            const int last = incoming ? link.target_end_line : link.line;
            const bool selected_owner = named_target ? names_target(link) : std::any_of(candidates.begin(), candidates.end(), [&](const Json& c) {
                return c.at("path") == seed && c.at("start_line").get<int>() <= last &&
                       first <= c.at("end_line").get<int>();
            });
            if (!selected_owner && !direct_callee) return;
            // An old import can locate a possible file, but cannot establish
            // a current edge. Only an independently verified, named declaration
            // from that file may join the selected excerpts.
            if (selected_only) {
                if (!incoming && link.kind == "source-import" && retained.size() < kLinks)
                    retained.push_back({&link, false});
                return;
            }
            ++total;
            context["eligible_relations"] = context.at("eligible_relations").get<std::size_t>() + 1;
            if (context["relations"].size() == kLinks || (incoming && incoming_count == kIncomingSites)) return;
            if (incoming && script_site_kind(link.kind) &&
                !site_consumers.insert(link.path).second) return;
            if (incoming) ++incoming_count;
            ++returned;
            retain(link, incoming);
        };
        // Usage questions reserve their existing incoming budget for actual
        // call and JSX sites before filling it with other declared references.
        const auto is_site = [&](auto index) {
            const auto& kind = graph.links.at(index).kind;
            return script_site_kind(kind);
        };
        if (incoming) for (const auto index : edges->second)
            if (is_site(index)) select_edge(index);
        for (const auto index : edges->second) {
            if (!incoming || !is_site(index)) select_edge(index);
        }
        if (selected_only) return;
        context["relation_inventories"].push_back({{"path", seed},
            {"scope", incoming ? "incoming-declared-references" : "selected-source-ranges"},
            {"returned", returned}, {"total", total}, {"omitted", total - returned}, {"complete", total == returned}});
    };
    if (!selected_only && incoming_terms) for (const auto& seed : seeds) select_relations(seed, true);
    if (intent != QuestionIntent::direct_callers && intent != QuestionIntent::imports && intent != QuestionIntent::callback)
        for (const auto& seed : seeds) select_relations(seed, false);
    // A selected static call and the requested method body belong
    // together. Keep incoming reservations and the ordinary payload
    // order for every other relation, including unrelated imports.
    auto outgoing = retained.begin() + static_cast<std::ptrdiff_t>(incoming_count);
    const bool examples = !selected_only && !candidates.empty() &&
                          candidates.front().value("range_origin", "") == "call-site-window";
    const auto paired_method = [&](const GraphLink& link) {
        return examples && link.kind == "source-call" && !link.resolution.target_class.empty() && link.target_start_line > 0 &&
            std::any_of(candidates.begin(), candidates.end(), [&](const Json& row) {
                return row.at("range_origin") == "call-site-window" && row.at("path") == link.path &&
                    row.at("start_line") <= link.line && link.line <= row.at("end_line");
            });
    };
    if (examples)
        outgoing = std::stable_partition(outgoing, retained.end(), [&](const RelatedLink& item) {
            return paired_method(*item.link);
        });
    std::stable_partition(outgoing, retained.end(),
                          [](const RelatedLink& related) { return related.link->target_start_line == 0; });
    std::set<std::tuple<std::string, int, int>> related;
    std::size_t attempted_related = 0;
    const auto selected_count = context["bodies"].size();
    // Spend at most one existing related slot on the missing half of
    // a local function and call. Never follow a previous graph during refresh.
    if (pair) {
        const auto& file = contents.at(pair->call->path);
        const auto offsets = source_line_offsets(file.text);
        const auto& selected = context.at("bodies").at(pair->selected);
        if (auto part = pair->complement(options, selected, file.text, offsets)) {
            const auto begin = part->at("byte_start").get<std::size_t>();
            const auto end = part->at("byte_end").get<std::size_t>();
            append_body(std::move(*part), std::string_view(file.text).substr(begin, end - begin), "related");
            ++attempted_related;
        }
    }
    if (companion && attempted_related < kRelatedBodies) {
        const auto& content = contents.at(companion->at("path").get_ref<const std::string&>()).text;
        const auto begin = companion->at("byte_start").get<std::size_t>();
        const auto end = companion->at("byte_end").get<std::size_t>();
        append_body(std::move(*companion), std::string_view(content).substr(begin, end - begin), "related");
        ++attempted_related;
    }
    const GuardHint* guard = nullptr;
    bool unnamed_decision = false;
    bool unresolved_native = false;
    // An explicitly requested decision is more useful than an entire
    // included file. Charge it against the same related and byte budgets.
    if (!handler && !selected_only && !incoming_terms && intent == QuestionIntent::implementation &&
        selected_count && preference && preference->passages && preference->owner_index &&
        attempted_related < kRelatedBodies && context.at("omissions").empty()) {
        const auto& bodies = context.at("bodies");
        // A truncated adjacency list cannot select between namesakes.
        const auto edges = context.at("eligible_relations") == retained.size()
            ? std::span<const RelatedLink>(retained) : std::span<const RelatedLink>{};
        const auto site = DecisionSite::select(*preference, query, bodies, edges, selected_count);
        unresolved_native = !site && !preference->unbound_name.empty();
        if (site) {
            unnamed_decision = site->method.empty() || site->inferred;
            const auto& path = bodies.at(site->index).at("path").get_ref<const std::string&>();
            const auto& content = contents.at(path).text;
            if (auto extra = site->excerpt(options, *preference, query, bodies, content, &decisions)) {
                const auto start = extra->at("byte_start").get<std::size_t>();
                const auto end = extra->at("byte_end").get<std::size_t>();
                append_body(std::move(*extra), std::string_view(content).substr(start, end - start), "related");
                ++attempted_related;
            } else if (preference->guard && (site->method.empty() ||
                       (site->inferred && preference->guard->path == path))) {
                // A name inferred from a leading signature is only a
                // suggestion. Keep an independent check in the same file
                // eligible without attributing it to that declaration.
                guard = &*preference->guard;
            }
        }
    }
    if (!selected_only && !incoming_terms && intent == QuestionIntent::implementation &&
        selected_count && preference && preference->passages && attempted_related < kRelatedBodies &&
        context.at("omissions").empty()) {
        const auto& bodies = context.at("bodies");
        for (std::size_t i = 0; i < selected_count; ++i) {
            const auto& lead = bodies.at(i);
            const auto& path = lead.at("path").get_ref<const std::string&>();
            if (!path.ends_with(".java") || (!preference->target_file.empty() && preference->target_file != path)) continue;
            // A call to a named method is often in an unrelated caller.
            // Check indexed declarations before spending a syntax probe.
            // An unavailable range inventory still permits direct parsing.
            if (preference->owner_index) {
                const int last = lead.at("end_line");
                const auto owners = preference->owner_index->overlapping(path, lead.at("start_line"), last, true);
                if (!owners.empty() && std::none_of(owners.begin(), owners.end(), [&](const auto& owner) {
                        return (!owner.last || owner.last > last) && mentions_identifier(query, owner.name);
                    })) continue;
            }
            const auto& text = contents.at(path).text;
            const auto& canonical = sources.find(path)->first;
            if (auto part = named_invocation(*preference->passages, query, bodies, lead, text, decisions,
                                             {cache ? &cache->invocations : nullptr, &canonical})) {
                const auto start = part->at("byte_start").get<std::size_t>();
                const auto end = part->at("byte_end").get<std::size_t>();
                append_body(std::move(*part), std::string_view(text).substr(start, end - start), "related");
                ++attempted_related;
                break;
            }
        }
    }
    const auto collect = [&](const GraphLink* link, bool incoming, bool supplemental) {
        const auto& path = incoming ? link->path : link->resolved_path;
        // Explicit identifiers use the unambiguous import probe. A
        // supplemental call has its own independently bound declaration.
        if (!incoming && !supplemental && link->kind == "source-call" && !paired_method(*link) &&
            std::any_of(retained.begin(), retained.end(), [&](const RelatedLink& item) {
                return !item.incoming && item.link->kind == "source-import" &&
                       item.link->path == link->path && item.link->resolved_path == path;
            })) return;
        int first = incoming ? link->line : link->target_start_line;
        int last = incoming ? link->line : link->target_end_line;
        if (!related.emplace(path, first, last).second) return;
        std::optional<FactRow> declaration;
        const auto omit_related = [&](const char* reason) {
            omit(path, reason, selected_only ? "selected" : "related");
            if (first > 0) {
                auto& item = context["omissions"].back();
                item["start_line"] = first;
                item["end_line"] = last;
                item["target_symbol"] = declaration ? declaration->symbol_name : link->target;
            }
        };
        if (selected_only) {
            if (!sources.contains(path) || attempted_related == kRelatedBodies || query.empty()) return;
            declaration = matching_declaration(options, *link, context.at("bodies"), query);
            if (!declaration) return;
            first = declaration->start_line;
            last = declaration->end_line;
        }
        if (!sources.contains(path)) { omit_related("not-scanned-source"); return; }
        if (!contents.contains(path) &&
            (attempted_related == kRelatedBodies || contents.size() - seeds.size() >= kRelatedBodies)) {
            omit_related("related-body-budget");
            return;
        }
        if (file_budget > kSourceBytes - source_bytes && !contents.contains(path) &&
            source_file_metadata(options.root / path, "read-source-metadata").byte_count > kSourceBytes - source_bytes) {
            omit_related("related-body-budget");
            return;
        }
        const auto& materialized = read(path);
        const auto& content = materialized.text;
        bool excerpt = false;
        if (!selected_only && !incoming_terms && first == 0 && link->kind == "source-import" &&
            content.size() > kRelatedFileBytes && !query.empty()) {
            declaration = matching_declaration(options, *link, context.at("bodies"), query);
            if (declaration) {
                first = declaration->start_line;
                last = declaration->end_line;
            } else if (operations.words && attempted_related < kRelatedBodies) {
                // A file import has no narrower symbol binding. Reuse an
                // existing operation excerpt from that file before probing.
                for (const auto& body : context.at("bodies"))
                    if (body.at("path") == path && body.at("range_origin") == "operation-window") return;
                if (auto window = operations.find(path, content).primary) {
                    first = window->at("start_line").get<int>();
                    last = window->at("end_line").get<int>();
                    excerpt = true;
                }
            }
        }
        const bool ranged = first > 0;
        // An import may be omitted, already covered or delivered whole.
        // Only a range needs random access to line starts.
        const auto offsets = ranged ? source_line_offsets(content) : std::vector<std::size_t>{};
        const auto text = ranged ? source_physical_view(content, offsets, first, last) : std::string_view(content);
        const auto begin = ranged ? offsets.at(static_cast<std::size_t>(first - 1)) : 0;
        const auto end = begin + text.size();
        auto& bodies = context["bodies"];
        const auto covered = std::find_if(bodies.begin(), bodies.end(), [&](const Json& body) {
            return body.at("path") == path && body.at("byte_start").get<std::size_t>() <= begin &&
                   body.at("byte_end").get<std::size_t>() >= end;
        });
        // The ranked answer can already contain this exact direct callee.
        // Preserve the call site on that body and the independent graph
        // locator, without spending a second text slot or clipping either.
        if (intent == QuestionIntent::callees && link->kind == "source-call" && covered != bodies.end() &&
            covered->at("range_origin") == "referenced-definition" &&
            covered->value("target_symbol", "") == link->target &&
            covered->at("byte_start") == begin && covered->at("byte_end") == end) {
            Json evidence{{"source_path", link->path}, {"source_line", link->line},
                          {"relation_kind", link->kind}, {"also_related", true}};
            const auto extra = evidence.dump().size() - 1;
            if (serialized_bodies + extra <= kSerializedBodyBytes) {
                covered->update(evidence);
                serialized_bodies += extra;
                return;
            }
        }
        // Keep a precise, typed call locator even when a ranked fragment
        // already contains the line along with unrelated source.
        if (covered != bodies.end() && !(incoming && script_site_kind(link->kind)) &&
            !(intent == QuestionIntent::callees && link->kind == "source-call")) {
            // Replacing a whole dependency with the exact same selected
            // bytes must not demote it when the compact view spends its budget.
            constexpr std::string_view marker = R"(,"also_related":true)";
            if (!selected_only && !incoming && !ranged && covered->at("role") == "selected" &&
                covered->at("state") == "complete" && covered->at("byte_start") == begin &&
                covered->at("byte_end") == end && !covered->contains("also_related") &&
                serialized_bodies + marker.size() <= kSerializedBodyBytes) {
                (*covered)["also_related"] = true;
                serialized_bodies += marker.size();
            }
            return;
        }
        if (attempted_related == kRelatedBodies) { omit_related("related-body-budget"); return; }
        if (text.size() > kRelatedFileBytes) { omit_related(ranged ? "related-range-too-large" : "related-file-too-large"); return; }
        ++attempted_related;
        const auto end_line = ranged ? static_cast<std::size_t>(last) : content.empty() ? std::size_t{1} :
            1 + static_cast<std::size_t>(std::count(content.begin(), content.end() - 1, '\n'));
        const auto span_hash = fnv1a64(text);
        if (declaration && span_hash != declaration->span_hash)
            throw_index_error("source-read-span-mismatch", "Selected span does not match its source bytes.", false);
        const auto origin = incoming ? "declared-reference-site" : ranged ? link->resolution.range_origin : "whole-related-file";
        Json body{{"path", path}, {"source_content_hash", sources.at(path)}, {"span_hash", span_hash},
            {"byte_start", begin}, {"byte_end", end}, {"start_line", ranged ? first : 1}, {"end_line", end_line},
            {"range_origin", declaration ? "query-matched-declaration" : excerpt ? "related-operation-window" : origin}};
        if (!excerpt) body["target_symbol"] = declaration ? declaration->symbol_name : link->target;
        if (!selected_only) {
            body["source_path"] = link->path;
            body["source_line"] = link->line;
            body["relation_kind"] = link->kind;
            // Keep equal component names from different modules distinct
            // when the client counts the examples that fit its final view.
            if (incoming && script_site_kind(link->kind))
                body["target_path"] = link->resolved_path;
        }
        append_body(std::move(body), text, selected_only ? "selected" : "related");
    };
    for (const auto& [link, incoming] : retained) collect(link, incoming, false);
    // Only already verified Python text may fill spare slots after graph evidence.
    if (!selected_only && !incoming_terms && intent == QuestionIntent::implementation &&
        selected_count && preference && preference->passages && attempted_related < kRelatedBodies &&
        context.at("omissions").empty()) {
        const auto& bodies = context.at("bodies");
        if (const auto* path = python_operation_file(seeds, query, preference->target_file)) {
            const auto& text = contents.at(*path).text;
            const auto lead = std::find_if(bodies.begin(), bodies.end(), [&](const auto& b) { return b.at("path") == *path; });
            require_context(lead != bodies.end());
            // Only the manifest owns a stable key. The lead and text are
            // request-local and may have different addresses on every read.
            const auto& canonical = sources.find(*path)->first;
            auto parts = python_operation_details(*preference->passages, query, bodies, *lead, text,
                decisions, kRelatedBodies - attempted_related, {cache ? &cache->python : nullptr, &canonical});
            for (auto& part : parts) {
                const auto start = part.at("byte_start").get<std::size_t>();
                const auto end = part.at("byte_end").get<std::size_t>();
                append_body(std::move(part), std::string_view(text).substr(start, end - start), "related");
                ++attempted_related;
            }
        }
    }
    // Reuse one spare related-body slot, after graph evidence. No additional
    // source files are opened and a partial refresh never follows the old index.
    if (!selected_only && attempted_related < kRelatedBodies) {
        for (const auto& row : candidates) {
            const auto origin = row.value("range_origin", "");
            const SourcePassageQuery* partition = nullptr;
            if (origin == "syntax-partition" && &row == &candidates.front() && !incoming_terms &&
                intent == QuestionIntent::implementation && preference && preference->passages &&
                preference->declarations.empty() && preference->target_file.empty() && !preference->prefers_files() &&
                preference->passages->seeks_predicate()) {
                partition = preference->passages;
            } else if (origin != "implementation-window" && origin != "referenced-definition") continue;
            const auto& path = row.at("path").get_ref<const std::string&>();
            const auto same_file = [&](const auto& other) { return other.at("path") == path; };
            const auto& bodies = context.at("bodies");
            if (std::count_if(candidates.begin(), candidates.end(), same_file) != 1 ||
                std::count_if(bodies.begin(), bodies.end(), same_file) != 1) continue;
            const auto& content = contents.at(path).text;
            auto extra = implementation_continuation(options, row, content, partition);
            if (!extra) continue;
            const auto start = extra->at("byte_start").get<std::size_t>();
            const auto end = extra->at("byte_end").get<std::size_t>();
            append_body(std::move(*extra), std::string_view(content).substr(start, end - start), "related");
            ++attempted_related;
            break;
        }
    }
    // A use site is also a candidate generator. Explicit relations and
    // verified continuations get first use of both inventories. A graph
    // edge supplies its own coordinates, without guessing from an import.
    const bool descriptive = intent == QuestionIntent::implementation || intent == QuestionIntent::definition ||
                             intent == QuestionIntent::literal;
    if (descriptive && !selected_only && !incoming_terms && selected_count &&
        context.at("bodies").front().at("path") == seeds.front()) {
        const auto* call = leading_call(graph, context.at("bodies").front());
        if (!call && attempted_related < kRelatedBodies && retained.size() < kLinks &&
            preference && preference->focus == SourceFocus::lexical && preference->declarations.empty())
            call = asserted_implementation(graph, context.at("bodies"), query);
        if (call && !mentions_identifier(query, call->target)) {
            // A matching example can come from a later selected file.
            auto& inventories = context["relation_inventories"];
            const auto record = std::find_if(inventories.begin(), inventories.end(), [&](const auto& entry) {
                return entry.at("path") == call->path;
            });
            require_context(record != inventories.end());
            auto& inventory = *record;
            const auto increment = [](Json& value) { value = value.get<std::size_t>() + 1; };
            increment(context["eligible_relations"]);
            increment(inventory["total"]);
            if (retained.size() < kLinks) {
                increment(inventory["returned"]);
                retain(*call, false);
                collect(call, false, true);
            } else {
                increment(inventory["omitted"]);
                inventory["complete"] = false;
            }
        }
    }
    if (!selected_only && intent == QuestionIntent::implementation && !incoming_terms && selected_count &&
        attempted_related < kRelatedBodies && preference && preference->passages && preference->owner_index &&
        context.at("bodies").front().at("path") == seeds.front()) {
        const auto& selected = context.at("bodies");
        ImplementationSearch search(*preference, selected, selected_count);
        const auto extend = [&](std::size_t index) {
            const auto& file = contents.at(selected.at(index).at("path").get_ref<const std::string&>());
            const auto offsets = source_line_offsets(file.text);
            auto evidence = search.inspect(options, index, file.text, offsets);
            if (!evidence.primary) return false;
            for (auto* part : {&evidence.primary, &evidence.companion}) {
                if (!*part || attempted_related == kRelatedBodies) break;
                const auto left = (*part)->at("byte_start").get<std::size_t>();
                const auto right = (*part)->at("byte_end").get<std::size_t>();
                append_body(std::move(**part), std::string_view(file.text).substr(left, right - left), "related");
                ++attempted_related;
            }
            return true;
        };
        const auto choice = search.description();
        if (!extend(0) && choice && *choice != 0) extend(*choice);
    }
    // Only a spare related slot may carry this independent name hint.
    // The declaration start comes from this publication; never infer a range
    // past the next known declaration or treat the excerpt as a call edge.
    SourceTerminology::NameHints names;
    if (!selected_only && !incoming_terms && intent == QuestionIntent::implementation &&
        preference && preference->passages && preference->owner_index && preference->target_file.empty() &&
        preference->declarations.empty() && attempted_related < kRelatedBodies && selected_count) {
        const bool inspect = unnamed_decision && query.size() <= 512 && !preference->prefers_files() &&
            (preference->passages->seeks_guard() || preference->passages->local_condition() ||
             preference->passages->guard_goal().actions);
        names = preference->owner_index->name_hints(*preference->passages,
            inspect ? std::span<const std::string>(seeds) : std::span<const std::string>{});
        const auto supplement = [&] {
            const auto& hint = names.compound;
            if (!hint || !sources.contains(hint->path)) return;
            const auto& path = hint->path;
            const int first = hint->line;
            for (const auto& body : context.at("bodies"))
                if (body.at("path") == path && body.at("start_line") <= first && body.at("end_line") >= first) return;
            const auto* bound = read_extra(path);
            if (!bound) return;
            const auto& file = *bound;
            auto offsets = source_line_offsets(file.text);
            if (offsets.back() == file.text.size()) offsets.pop_back();
            if (first < 1 || static_cast<std::size_t>(first) > offsets.size()) return;
            auto last = std::min(first + 20, static_cast<int>(offsets.size()));
            for (const auto& decl : preference->owner_index->overlapping(path, first, last, true)) {
                if (decl.first > first) last = std::min(last, decl.first - 1);
                if (decl.first == first && decl.last) last = std::min(last, decl.last);
            }
            auto text = source_physical_view(file.text, offsets, first, last);
            while (last > first && text.size() > 960)
                text = source_physical_view(file.text, offsets, first, --last);
            const auto begin = offsets[first - 1], end = begin + text.size();
            if (text.size() > 960 ||
                !mentions_identifier(source_code_only(text), hint->name)) return;
            append_body({{"path", path}, {"source_content_hash", sources.at(path)}, {"span_hash", fnv1a64(text)},
                {"byte_start", begin}, {"byte_end", end}, {"start_line", first}, {"end_line", last},
                {"range_origin", "compound-name-window"}}, text, "related");
            ++attempted_related;
        };
        supplement();
    }
    // A free description gets only a spare slot, after graph and declaration
    // evidence. Do not read another file or follow an old hint during refresh.
    // An oversized import stays reported. It does not invalidate a
    // verified decision in a different, already materialized source.
    if (guard && attempted_related < kRelatedBodies &&
        std::all_of(context.at("omissions").begin(), context.at("omissions").end(), [&](const Json& omission) {
            return omission.at("role") == "related" && omission.at("reason") == "related-file-too-large" &&
                   omission.at("path") != guard->path;
        }) &&
        std::find(seeds.begin(), seeds.end(), guard->path) != seeds.end()) {
        require_context(sources.at(guard->path) == guard->content_hash);
        const auto& text = contents.at(guard->path).text;
        if (auto extra = guard_detail(*guard, context.at("bodies"), text)) {
            const auto start = extra->at("byte_start").get<std::size_t>();
            const auto end = extra->at("byte_end").get<std::size_t>();
            append_body(std::move(*extra), std::string_view(text).substr(start, end - start), "related");
            ++attempted_related;
        }
    }
    const bool inspect_names = !names.owners.empty() && context.at("omissions").empty();
    const bool inspect_branches = !selected_only && preference &&
        (unnamed_decision || (preference->condition && !preference->branches.requested_owner.empty())) &&
        (preference->collect_guard || preference->condition) &&
        (!preference->branches.sites.empty() || preference->branches.exact_owner) &&
        std::all_of(context.at("omissions").begin(), context.at("omissions").end(), [&](const Json& omission) {
            return omission.at("role") == "related" && omission.at("reason") == "related-file-too-large" &&
                (!preference->branches.exact_owner || omission.at("path") != preference->branches.exact_owner->path) &&
                std::none_of(preference->branches.sites.begin(), preference->branches.sites.end(),
                    [&](const auto& site) { return omission.at("path") == site.path; });
        });
    if ((inspect_names || inspect_branches) && attempted_related < kRelatedBodies) {
        std::vector<DecisionSource> verified;
        for (const auto& path : seeds) verified.push_back({path, contents.at(path).text});
        auto& bodies = context.at("bodies");
        DecisionMatch decision;
        if (inspect_names)
            decision = decision_in_functions(options, *preference, bodies, verified, names, decisions);
        auto& detail = decision.detail;
        auto priority = decision.covered;
        if (detail && preference->passages->guard_goal().actions) priority = bodies.size();
        if (!detail && !priority && inspect_branches)
            detail = decision_from_branches(options, preference->condition ? *preference->condition : *preference->passages,
                                            bodies, verified, preference->branches, decisions);
        if (detail) {
            const auto& text = contents.at(detail->at("path").get_ref<const std::string&>()).text;
            const auto start = detail->at("byte_start").get<std::size_t>();
            const auto end = detail->at("byte_end").get<std::size_t>();
            append_body(std::move(*detail), std::string_view(text).substr(start, end - start), "related");
            ++attempted_related;
        }
        constexpr std::string_view marker = R"(,"guarded_operation":true)";
        if (priority && *priority < bodies.size() && serialized_bodies + marker.size() <= kSerializedBodyBytes) {
            bodies[*priority]["guarded_operation"] = true;
            serialized_bodies += marker.size();
        }
    }
    if (!selected_only && !incoming_terms && intent == QuestionIntent::implementation && !handler &&
        preference && preference->passages && preference->declarations.empty() && !preference->prefers_files() &&
        preference->target_file.empty() && selected_count && query.size() <= 512 &&
        attempted_related < kRelatedBodies && context.at("omissions").empty()) {
        const auto& lead = context.at("bodies").front();
        const auto& text = contents.at(lead.at("path").get_ref<const std::string&>()).text;
        const auto& rows = context.at("bodies");
        auto check = nearby_check(options, *preference->passages, rows, text, decisions);
        if (!check && (unnamed_decision || unresolved_native) && preference->owner_index &&
            preference->owner_index->has_native_bodies()) {
            std::vector<DecisionSource> verified;
            for (const auto& path : seeds) verified.push_back({path, contents.at(path).text});
            check = native_check(options, *preference, query, rows, verified, decisions);
        }
        if (check) {
            const auto begin = check->at("byte_start").get<std::size_t>();
            const auto end = check->at("byte_end").get<std::size_t>();
            const auto& source = contents.at(check->at("path").get_ref<const std::string&>()).text;
            append_body(std::move(*check), std::string_view(source).substr(begin, end - begin), "related");
            ++attempted_related;
        }
        if (attempted_related < kRelatedBodies && context.at("omissions").empty() &&
            (query.find(',') != query.npos || mentions_identifier(query, "and"))) {
            std::vector<DecisionSource> verified;
            for (const auto& path : seeds) verified.push_back({path, contents.at(path).text});
            if (auto field = complementary_field_write(options, *preference, rows, verified, decisions)) {
                const auto begin = field->at("byte_start").get<std::size_t>();
                const auto end = field->at("byte_end").get<std::size_t>();
                const auto& source = contents.at(field->at("path").get_ref<const std::string&>()).text;
                append_body(std::move(*field), std::string_view(source).substr(begin, end - begin), "related");
            }
        }
    }
    // Keep selected locators stable. The compact view schedules text by intent.
    auto& bodies = context["bodies"];
    if (!selected_only && intent == QuestionIntent::implementation && !incoming_terms) {
        for (std::size_t i = 0; i < selected_count; ++i) {
            auto& body = bodies[i];
            const auto& file = contents.at(body.at("path").get_ref<const std::string&>());
            complete_source_lines(body, bodies, file, serialized_bodies);
        }
    }
    const auto extra = bodies.begin() + static_cast<std::ptrdiff_t>(selected_count);
    if (selected_only) std::rotate(bodies.begin(), extra, bodies.end());
    else std::stable_partition(extra, bodies.end(),
        [](const Json& body) { return body.at("range_origin") == "query-matched-declaration"; });
    if (scope == SourceContextScope::selected_with_omissions &&
        (bodies.empty() || !shows_declaration(options, bodies.front(),
            contents.at(bodies.front().at("path").get_ref<const std::string&>()).text, query)))
        throw_index_error("source-read-hash-mismatch", "Source bytes no longer match their published binding.");
    context["relations_omitted"] = context.at("eligible_relations").get<std::size_t>() - context["relations"].size();
    context["materialization_source_bytes"] = source_bytes;
    context["collection_complete"] = !selected_only && !candidates.empty() && context["omissions"].empty() &&
        std::all_of(context["bodies"].begin(), context["bodies"].end(),
            [](const Json& body) { return body.at("state") == "complete"; }) &&
        context["relations_omitted"] == 0 && std::all_of(context["relation_inventories"].begin(),
        context["relation_inventories"].end(), [](const Json& row) { return row.at("complete") == true; });
    if (!selected_only && preference && !preference->call_ambiguity.groups.empty()) {
        Json groups = Json::array();
        bool limited = preference->call_ambiguity.limited;
        for (const auto& target : preference->call_ambiguity.groups) {
            if (target.path.size() > 256) { limited = true; continue; }
            groups.push_back({{"path", target.path}, {"symbol", target.symbol}, {"declaration_line", target.line},
                              {"end_line", target.end_line}, {"sites_found", target.sites},
                              {"consumer_files", target.consumers}});
        }
        context["call_ambiguity"] = {{"status", "ambiguous"}, {"scope", "observed-static-calls"},
            {"runtime_reachability_proven", false}, {"groups", std::move(groups)}, {"limited", limited}};
    }
    require_context(context.dump().size() <= kContextBytes);
    return context;
}
}
