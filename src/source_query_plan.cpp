#include "source_query_plan.h"
#include "source_discovery.h"
#include "context_internal.h"
#include "source_relations.h"
#include "source_terminology.h"
#include <re2/re2.h>

namespace shin::context {
namespace {
// Interpret a path as a constraint on the declaration, never as an
// extra ranking point for an otherwise unrelated occurrence. This only
// compares names in the admitted inventory. No query path is opened.
struct ScopedQuestion {
    std::string clause;
    std::string file;

    explicit ScopedQuestion(std::string_view query) {
        static const re2::RE2 qualifier(
            R"rx((?i)(\b(?:in|from|within)\s+(\x60[^\x60\n]+\x60|"[^"\n]+"|'[^'\n]+'|[^\s?,;"'\x60]+)))rx");
        re2::StringPiece match, name;
        if (!re2::RE2::PartialMatch(query, qualifier, &match, &name)) return;
        if (name.ends_with('.')) name.remove_suffix(1);
        if (name.size() > 1 && (name.front() == '\x60' || name.front() == '"' || name.front() == '\'')) {
            name.remove_prefix(1);
            name.remove_suffix(1);
        }
        if (name.find_first_of("./\\") == name.npos) return;
        if (name.starts_with("./")) name.remove_prefix(2);
        if (name.empty()) return;
        file.assign(name);
        const auto at = static_cast<std::size_t>(match.data() - query.data());
        clause.assign(query.substr(0, at));
        clause.append(query.substr(at + match.size()));
        if (!at && clause.starts_with(',')) clause.erase(0, 1);
    }
};

struct DependencyQuestion {
    QuestionIntent direction;
    std::string_view subject;
    bool allows_non_call_usage;
};

// A delivery instruction can request both a site and its declaration.
// It must never authorize an excluded, indirect or second caller target.
bool mixed_relation(std::string_view question) {
    static const re2::RE2 excluded(R"((?i:\b(?:except|excluding|neither|nor|without|never|not|cannot|avoid|outside|indirect(?:ly)?|transitive(?:ly)?)\b|n't))");
    static const re2::RE2 compound(R"((?i:\b(?:and|or)\b))");
    static const re2::RE2 delivery(R"((?i)^\s*include\s+[^?]+$)");
    if (re2::RE2::PartialMatch(question, excluded)) return true;
    const auto end = question.find('?');
    if (end != question.npos && re2::RE2::FullMatch(question.substr(end + 1), delivery))
        question = question.substr(0, end);
    return re2::RE2::PartialMatch(question, compound);
}

// Parse the operator and its argument together. In "who relies on X" the
// argument is the target. In "what does X rely on" it is the caller.
// A rejected clause must never be reparsed as a positive occurrence
// of its first identifier. Only a complete clause authorizes a count.
std::optional<DependencyQuestion> dependency_question(std::string_view question, QuestionIntent intent, bool mixed) {
    using Intent = QuestionIntent;
    if (intent == Intent::literal || intent == Intent::definition ||
        question.size() > 512 || question.find_first_of("/\\\"#") != question.npos) return {};
    if (mixed) {
        // A denied relation is distinct from an ordinary lookup. A broad
        // topic such as "tables and dialogs" can still use component search.
        if (intent == Intent::callers || intent == Intent::callback || intent == Intent::callees)
            return DependencyQuestion{Intent::literal, {}, false};
        return {};
    }
    struct Clause {
        Intent direction;
        re2::RE2 pattern;
        Clause(Intent kind, std::string_view before, std::string_view after = {})
            : direction(kind), pattern(std::string(R"((?i)^\s*(?:please\s+)?)") + std::string(before) +
                R"(\s+(?:the\s+)?(?:code\s+for\s+)?([a-z_$][\w$]*(?:\.[a-z_$][\w$]*|(?:\s+[a-z][a-z0-9]*){0,5}?)|\x60[a-z_$][\w$]*(?:\.[a-z_$][\w$]*)?\x60)(?:\(\))?)" +
                std::string(after) + R"(\s*[?.]?\s*$)") {}
    };
    static const Clause clauses[] = {
        {Intent::callback, R"((?:where|how|when|to whom|which(?:\s+\w+){0,3})\s+(?:is|was|gets?))",
            R"(\s+(?:used|passed|supplied|provided)\s+as\s+(?:an?\s+)?(?:callback|call back|prop|argument|handler|parameter|listener))"},
        {Intent::callback, R"((?:who|what|which)(?:\s+\w+){0,3}\s+(?:receive[sd]?|take[sn]?|pass(?:es)?|use[sd]?))",
            R"(\s+as\s+(?:an?\s+)?(?:callback|call back|prop|argument|handler|parameter|listener))"},
        {Intent::imports, R"((?:who|what|which)(?:\s+\w+){0,3}\s+imports?)"},
        {Intent::imports, R"((?:where|how)\s+is)", R"(\s+imported)"},
        // "calls" can be the object of "make" rather than a verb with
        // the next words as its object. Resolve nominal frames first.
        {Intent::callees, R"((?:(?:what|which|list|show)(?:\s+are)?\s+)?(?:the\s+)?(?:direct\s+)?(?:calls?|invocations?)\s+(?:(?:is|are)\s+)?(?:made|issued|initiated)\s+(?:by|from|inside|within))"},
        {Intent::callees, R"((?:what|which)\s+(?:direct\s+)?(?:calls?|invocations?)\s+(?:does|do))",
            R"(\s+(?:directly\s+)?(?:make|issue|initiate))"},
        {Intent::callers, R"((?:who|what|which)(?:\s+\w+){0,3}\s+(?:makes?|issues?|initiates?)\s+(?:(?:a|the)\s+)?(?:direct\s+)?(?:calls?|invocations?)\s+to)"},
        {Intent::callees, R"((?:what|which)(?:\s+\w+){0,3}\s+(?:does|do))",
            R"(\s+(?:directly\s+)?(?:call(?:\s+into)?|invoke|use|depend\s+on|rely\s+(?:on|upon)|delegate\s+to)(?:\s+(?:directly|internally))?)"},
        {Intent::callees, R"((?:what|which)(?:\s+\w+){0,3}\s+(?:is|are|gets?)\s+(?:directly\s+)?(?:called|invoked|used)\s+(?:by|from))"},
        {Intent::callees, R"((?:(?:list|show|find|what\s+are)(?:\s+me)?\s+)?(?:the\s+)?(?:direct\s+)?(?:callees|dependencies)\s+of)"},
        {Intent::callers, R"((?:what|where|who|which)(?:\s+\w+){0,3}\s+(?:is|are))",
            R"(\s+(?:directly\s+)?(?:called|invoked|used)(?:\s+(?:by|from))?)"},
        {Intent::callers, R"((?:(?:list|show|find|what\s+are|who\s+is)(?:\s+me)?\s+)?(?:(?:the|all)\s+)?(?:direct\s+)?(?:callers?|dependents|call\s+sites?)\s+(?:of|for|to))"},
        // Prefer the first verb. A later "use" can start a hook name.
        {Intent::callers, R"((?:who|what|which)(?:\s+\w+){0,6}?\s+(?:directly\s+)?(?:calls?(?:\s+into)?|invokes?|uses?|depends?\s+on|rel(?:y|ies)\s+(?:on|upon)|delegates?\s+to))",
            R"((?:\s+directly)?)"}
    };
    for (const auto& clause : clauses) {
        re2::StringPiece argument;
        if (!re2::RE2::FullMatch(question, clause.pattern, &argument)) continue;
        // "use" in a compound hook name is not the question's verb.
        static const re2::RE2 usage(R"((?i:\b(?:use|used|uses)\b))");
        const auto start = static_cast<std::size_t>(argument.data() - question.data());
        const bool allows_usage = re2::RE2::PartialMatch(question.substr(0, start), usage) ||
                                  re2::RE2::PartialMatch(question.substr(start + argument.size()), usage);
        if (argument.front() == '\x60') argument = argument.substr(1, argument.size() - 2);
        return DependencyQuestion{clause.direction, argument, allows_usage && clause.direction == Intent::callers};
    }
    return {};
}

// Take the subject once, before walking a potentially large graph. A bare
// lowercase word needs a syntactic slot or explicit quoting. An identifier
// embedded in a path qualifies a subject but cannot supply it.
std::string_view source_subject(std::string_view query, QuestionIntent intent) {
    if (intent != QuestionIntent::definition && intent != QuestionIntent::implementation) return {};
    static const re2::RE2 definition(
        R"((?i:\b(?:is|was)\s+([a-z_$][a-z0-9_$]*)\s+(?:defined|declared|implemented)\b|\b(?:definition|declaration)\s+of\s+([a-z_$][a-z0-9_$]*)))");
    re2::StringPiece left, right;
    if (intent == QuestionIntent::definition && re2::RE2::PartialMatch(query, definition, &left, &right)) {
        const auto& word = left.empty() ? right : left;
        if (word != "the" && word != "a" && word != "an") return {word.data(), word.size()};
    }
    const auto part = [](unsigned char ch) { return is_ascii_alnum(ch) || ch == '_' || ch == '$' || ch >= 128; };
    std::string_view result;
    for (std::size_t i = 0; i < query.size();) {
        if (!part(query[i])) { ++i; continue; }
        const auto start = i++;
        bool code = false;
        while (i < query.size() && part(query[i])) {
            code |= query[i] == '_' || query[i] == '$' || identifier_word_boundary(query, i);
            ++i;
        }
        const auto token = query.substr(start, i - start);
        const auto before = start ? query[start-1] : ' ';
        const auto after = i < query.size() ? query[i] : ' ';
        const bool quoted = before == '`' && after == '`';
        if (token.size() > 128 || before == '/' || after == '/' || before == '.' ||
            (after == '.' && i+1 < query.size() && part(query[i+1]))) continue;
        if (quoted) return token;
        if (!code) continue;
        if (!result.empty() && result != token) return {};
        result = token;
    }
    return result;
}

// Only round-trip an entire definition subject. Additional constraints
// and questions about callers stay with the lexical planner.
std::string_view definition_subject(std::string_view clause) {
    if (clause.size() > 256) return {};
    static const re2::RE2 form(
        R"((?i:\s*(?:(?:where\s+(?:is|was))\s+(.+?)\s+(?:defined|implemented)|(?:which\s+(?:source\s+)?file\s+implements|(?:(?:show|find|locate)\s+(?:the\s+)?)?definition\s+of)\s+(.+?))\s*[?.]?\s*))");
    re2::StringPiece left, right;
    if (!re2::RE2::FullMatch(clause, form, &left, &right)) return {};
    std::string_view subject = left.empty() ? right : left;
    if (subject.size() >= 2 && subject.front() == '\x60' && subject.back() == '\x60') {
        subject.remove_prefix(1);
        subject.remove_suffix(1);
    }
    if (subject.ends_with("()")) subject.remove_suffix(2);
    static const re2::RE2 words(R"([A-Za-z_][A-Za-z0-9_]*(?:(?: [A-Za-z0-9]+){0,7}|(?:::[A-Za-z_][A-Za-z0-9_]*){1,7}))");
    return re2::RE2::FullMatch(subject, words) ? subject : std::string_view{};
}

// A short method may have no glossary posting, or hundreds of namesakes.
// The ordinary term index already covers qualified C++ identifiers. Use
// only its complete intersection and never start a full fact scan here.
std::vector<DeclarationTarget> qualified_native_targets(const RuntimeOptions& options, std::string_view file,
                                                         std::string_view subject) {
    const auto separator = subject.rfind("::");
    if (separator == subject.npos || subject.size() > 128) return {};
    const std::string name(subject.substr(separator + 2));
    const auto groups = prepare_term_groups({{std::string(subject.substr(0, separator))}, {name}});
    auto candidates = load_generated_query_candidates(options, groups, 2);
    if (!candidates.from_terms_index || !candidates.term_index_coverage_complete ||
        candidates.facts.empty() || candidates.facts.size() > 512) return {};
    candidates.decisions.clear();
    candidates.contracts.clear();
    candidates.runbooks.clear();
    std::vector<DeclarationTarget> result;
    const auto suffix = "::" + std::string(subject);
    for_each_generated_fact_candidate(options, candidates, [&](const FactRow& row, SnapshotFactRef) {
        if (result.size() > 4 || row.record_type != "cpp-function" || row.symbol_name != name ||
            row.range_origin != "syntax" || row.status != "active" || row.verification_level != "source-observed" ||
            row.start_line < 1 || row.end_line < row.start_line || (!file.empty() && file != row.path)) return;
        if (std::none_of(row.identifier_terms.begin(), row.identifier_terms.end(), [&](const auto& term) {
                return term == subject || term.ends_with(suffix);
            })) return;
        result.push_back({row.path, std::string(subject), row.start_line, row.end_line, 0, 0, UsageKind::native_start});
    });
    if (result.size() > 4) return {};
    return result;
}

// A definition question can show several distinct declarations. Counts
// and call examples below require a single owner instead.
std::vector<DeclarationTarget> named_source_targets(const SourceGraph& graph, std::string_view file,
                                                    std::string_view subject) {
    std::vector<DeclarationTarget> result;
    for (const auto& edge : graph.links) {
        if (edge.status != "resolved" || !script_site_kind(edge.kind) || edge.target != subject ||
            edge.target_start_line <= 0 || (!file.empty() && file != edge.resolved_path)) continue;
        const auto& path = edge.resolved_path;
        const auto same = std::find_if(result.begin(), result.end(), [&](const auto& item) { return item.path == path; });
        if (same != result.end()) {
            if (same->line != edge.target_start_line) return {};
            if (edge.path != path) ++same->sites;
            continue;
        }
        if (result.size() == 4) return {};
        result.push_back({path, edge.target, edge.target_start_line, edge.target_end_line, 0,
                          edge.path == path ? 0U : 1U, UsageKind::definition});
    }
    std::stable_sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        return a.sites > b.sites;
    });
    return result;
}

// Keep homonymous declarations separate. Only a unique owner contributes
// ranked source examples. The other groups are addresses for follow-up.
std::vector<DeclarationTarget> incoming_sites(const SourceGraph& graph, std::string_view name,
                                              UsageKind usage, const std::string& file, CallAmbiguity* ambiguity) {
    if (name.empty()) return {};
    std::string_view owner;
    if (const auto dot = name.find('.'); dot != name.npos) {
        owner = name.substr(0, dot);
        name.remove_prefix(dot + 1);
    }
    std::vector<DeclarationTarget> owners;
    bool limited = false;
    // An explicit path also reduces work to the target's adjacency list.
    auto it = file.empty() ? graph.incoming.begin() : graph.incoming.find(file);
    for (; it != graph.incoming.end(); ++it) {
        const auto& [path, incoming] = *it;
        if (!file.empty() && file != path) break;
        struct Group {
            std::size_t consumers = 0, sites = 0;
            std::string_view previous;
            int previous_line = 0;
        };
        std::map<std::pair<int, int>, Group> by_range;
        for (auto i : incoming) {
            const auto& edge = graph.links[i];
            if (edge.target != name || !edge.target_start_line ||
                (!owner.empty() && edge.resolution.target_class != owner)) continue;
            if (usage == UsageKind::function_value ? !function_reference_kind(edge.kind) : edge.kind != "source-call")
                continue;
            if (edge.status != "resolved" || edge.resolution.range_origin != "syntax-declaration" ||
                edge.target_end_line < edge.target_start_line) return {};
            const auto range = std::pair{edge.target_start_line, edge.target_end_line};
            if (owners.size() + by_range.size() == 4 && !by_range.contains(range)) {
                limited = true;
                continue;
            }
            auto& group = by_range[range];
            if (group.previous != edge.path || group.previous_line != edge.line) ++group.sites;
            if (group.previous != edge.path) ++group.consumers;
            group.previous = edge.path;
            group.previous_line = edge.line;
        }
        for (const auto& [range, group] : by_range)
            owners.push_back({path, std::string(name), range.first, range.second, group.consumers, group.sites, usage});
        if (!ambiguity && owners.size() > 1) return {};
        if (limited) break;
    }
    if (owners.size() > 1) {
        if (ambiguity) *ambiguity = {std::move(owners), limited};
        return {};
    }
    return owners;
}

std::vector<DeclarationTarget> direct_call_targets(const SourceGraph& graph, const DependencyQuestion& request,
                                                  const std::optional<SourceVocabulary::Target>& spoken,
                                                  const std::string& file, CallAmbiguity& ambiguity) {
    const auto name = spoken ? std::string_view(spoken->name) : request.subject;
    if (request.direction != QuestionIntent::callees) {
        const auto kind = request.direction == QuestionIntent::callback ? UsageKind::function_value : UsageKind::call;
        auto targets = incoming_sites(graph, name, kind, file,
            kind == UsageKind::call && !spoken && !request.allows_non_call_usage ? &ambiguity : nullptr);
        if (targets.size() != 1 || (spoken && (spoken->path != targets.front().path ||
            spoken->line != targets.front().line))) return {};
        return targets;
    }
    const auto fits = [&](const GraphLink& edge) {
        return edge.kind == "source-call" && edge.status == "resolved" &&
               edge.resolution.range_origin == "syntax-declaration" && edge.target_start_line > 0 &&
               edge.target_end_line >= edge.target_start_line;
    };
    const auto& ids = graph.calls_by_owner;
    auto it = std::lower_bound(ids.begin(), ids.end(), name,
        [&](auto id, auto token) { return graph.links[id].source_symbol < token; });
    const GraphLink* owner = nullptr;
    int last = 0;
    std::size_t inspected = 0;
    const GraphLink* helper = nullptr;
    bool multiple = false;
    for (; it != ids.end(); ++it) {
        const auto& edge = graph.links[*it];
        if (edge.source_symbol != name) break;
        if (++inspected > 512) return {};
        if (!file.empty() && file != edge.path) continue;
        if (!owner) owner = &edge;
        if (edge.source_start_line < 1 || edge.path != owner->path ||
            edge.source_start_line != owner->source_start_line || edge.status != "resolved") return {};
        if (!fits(edge)) { multiple = true; continue; }
        last = std::max(last, edge.line);
        if (!helper) helper = &edge;
        else if (helper->resolved_path != edge.resolved_path || helper->target_start_line != edge.target_start_line ||
                 helper->target != edge.target) multiple = true;
    }
    if (!helper || !owner || (spoken && (spoken->path != owner->path || spoken->line != owner->source_start_line)))
        return {};
    std::vector<DeclarationTarget> result{{owner->path, owner->source_symbol, owner->source_start_line,
                                          last, 0, 0, UsageKind::callee}};
    // A dependency can already be a strong lexical result. Keep its
    // declaration in the ranked window instead of moving it to related text.
    if (!multiple && helper->resolved_path != owner->path &&
        source_implementation_candidate(helper->resolved_path))
        result.push_back({helper->resolved_path, helper->target, helper->target_start_line,
                          helper->target_end_line, 0, 0, UsageKind::dependency});
    return result;
}

bool jsx_question(std::string_view text) {
    static const re2::RE2 render(R"((?i:\brender(?:s|ed)?\b))");
    return re2::RE2::PartialMatch(text, render);
}

QuestionIntent bind_relation(sqlite3* db, const DependencyQuestion& request,
                             const SourceTerminology& terms, const SourceGraph& graph,
                             SourceQuery& input, SourcePreference& preference) {
    const bool spoken = request.subject.find_first_of(" \t\r\n") != request.subject.npos;
    const auto owner = spoken ? terms.spoken_declaration(db, request.subject, graph) : std::nullopt;
    if (!spoken || owner)
        preference.declarations = direct_call_targets(graph, request, owner, preference.target_file,
                                                      preference.call_ambiguity);
    if (request.direction == QuestionIntent::callees) {
        input.incoming_terms.reset();
        if (!spoken && !preference.declarations.empty()) {
            auto& first = preference.declarations.front();
            first.path_scoped = terms.has_competing_declaration(
                SourcePassageQuery(db, "", false, false), first.symbol, first.path, first.line);
        }
        return QuestionIntent::callees;
    }
    // Generic usage questions may instead have JSX or import evidence.
    if (request.allows_non_call_usage && preference.declarations.empty()) return input.intent;
    input.incoming_terms.reset();
    if (!preference.declarations.empty())
        input.incoming_terms = std::vector<std::string>{to_lower(preference.declarations.front().symbol)};
    return request.direction == QuestionIntent::callback ? QuestionIntent::callback : QuestionIntent::direct_callers;
}

} // namespace

std::string source_query_file_constraint(std::string_view query) {
    return ScopedQuestion(query).file;
}

std::string source_definition_identifier(std::string_view query) {
    const ScopedQuestion question(query);
    const auto subject = definition_subject(question.file.empty() ? query : std::string_view(question.clause));
    if (subject.size() > 128 || subject.find_first_of(" :") != subject.npos) return {};
    return std::string(subject);
}

SourceQueryPlan::SourceQueryPlan(const RuntimeOptions& options, sqlite3* raw, const std::string& query, SourceQuery parsed,
                                 const SourceTerminology& terminology, const Graph& current_graph,
                                 bool allow_graph, bool has_jsx)
    : input(std::move(parsed)), preference{input.focus, {}}, context_intent(input.intent) {
    auto& [terms, distinct_paths_first, incoming_terms, workspace_configuration, operation, focus, intent] = input;
    if (test_focus(focus)) {
        passage_query.emplace(raw, query, false, false);
        preference.test_terms = &*passage_query;
        return;
    }
    const bool eligible = allow_graph && !workspace_configuration && !operation && !preference.prefers_files();
    const ScopedQuestion question(query);
    const auto clause = question.file.empty() ? std::string_view(query) : std::string_view(question.clause);
    const bool mixed = eligible && clause.size() <= 512 && mixed_relation(clause);
    const auto request = eligible ? dependency_question(clause, intent, mixed) : std::nullopt;
    // Never shorten a qualified definition to a script or Python namesake.
    const bool qualified = intent == QuestionIntent::definition && clause.find("::") != clause.npos;
    const auto subject = request || qualified ? std::string_view{} : source_subject(clause, intent);
    if (eligible) {
        preference.target_file = question.file;
        allow_call_example = intent != QuestionIntent::literal && !mixed;
        if (request && request->direction == QuestionIntent::literal) {
            context_intent = QuestionIntent::literal;
            incoming_terms.reset();
        } else if (request && request->direction == QuestionIntent::imports) {
            context_intent = QuestionIntent::imports;
            incoming_terms = std::vector<std::string>{to_lower(std::string(request->subject))};
        } else if (request) {
            context_intent = bind_relation(raw, *request, terminology, current_graph(), input, preference);
        } else if (!subject.empty()) {
            preference.declarations = named_source_targets(current_graph(), question.file, subject);
            if (intent == QuestionIntent::definition && preference.declarations.empty() &&
                question.file.empty() && query.find_first_of("/\\") == query.npos && query.find(".py") == query.npos) {
                // A glossary start is not a complete declaration. Only use
                // it where append_declaration rechecks the grammar and name.
                if (auto target = terminology.exact_declaration(raw, subject);
                    target && target->path.ends_with(".py")) {
                    preference.declarations.push_back({target->path, target->name, target->line,
                                                       target->line, 0, 0, UsageKind::python_start});
                }
            }
            if (!preference.declarations.empty() && intent == QuestionIntent::implementation)
                preference.anchors = source_query_anchors(query);
        } else if ((incoming_terms || intent == QuestionIntent::callees) &&
                   focus != SourceFocus::components && !jsx_question(clause)) {
            // Preserve text matches, without completing a rejected request
            // from a lexical symbol or a separately ranked JSX declaration.
            context_intent = QuestionIntent::literal;
            incoming_terms.reset();
        }
        if (intent == QuestionIntent::definition && !request && !mixed && preference.declarations.empty()) {
            const auto name = definition_subject(clause);
            if (qualified) preference.declarations = qualified_native_targets(options, question.file, name);
            else if (!name.empty()) {
                for (const auto& hint : terminology.native_candidates(raw, name, question.file))
                    preference.declarations.push_back({hint.path, hint.name, hint.line, std::max(hint.line, hint.end_line),
                                                        0, 0, UsageKind::native_start});
            }
        }
        // Only an explicit definition or bare qualified lookup can choose
        // an opening. A question about the body keeps its operation evidence.
        if (!mixed && !request && !incoming_terms && preference.declarations.empty() &&
            question.file.empty() && clause.size() <= 512 && clause.find_first_of("/\\") == clause.npos &&
            (intent == QuestionIntent::definition || intent == QuestionIntent::lookup)) {
            static const re2::RE2 member(R"(\b([A-Z][\w$]{0,127})(?:[.#]|::)([a-zA-Z_]\w{0,79})\b(?:\(\))?)");
            std::string_view tail = clause, owner, name;
            if (re2::RE2::FindAndConsume(&tail, member, &owner, &name) &&
                !tail.starts_with("(") && !tail.starts_with("::") &&
                !(tail.size() > 1 && tail.front() == '.' && is_ascii_alnum(tail[1])) &&
                !re2::RE2::PartialMatch(tail, member) &&
                (intent == QuestionIntent::definition || re2::RE2::FullMatch(clause, member))) {
                const auto key = std::string(owner) + "." + std::string(name);
                if (const auto* hit = terminology.method_opening(key); hit && source_implementation_candidate(*hit->path))
                    preference.declarations.push_back({*hit->path, std::string(name), hit->first, hit->last,
                        0, 0, UsageKind::member_opening, false, hit->hash});
            }
        }
        // Only a general lookup or a usage question can be served by JSX.
        const bool allow_jsx = context_intent == QuestionIntent::callers ||
                               context_intent == QuestionIntent::lookup ||
                               context_intent == QuestionIntent::implementation ||
                               context_intent == QuestionIntent::definition;
        if (allow_jsx && has_jsx && preference.declarations.empty() &&
            (focus == SourceFocus::components || focus == SourceFocus::named)) {
            preference.declarations = component_targets(current_graph(), focus, query, terms, question.file);
            if (!preference.declarations.empty() && focus == SourceFocus::components && !incoming_terms)
                incoming_terms = terms;
        }
    }
    // In prose a mixed-case word may modify a common noun. Only relax
    // the unbound hint, never an explicit name or a resolved declaration.
    const bool modifier = [&] {
        if (subject.empty() || intent != QuestionIntent::implementation || !eligible ||
            !preference.declarations.empty() || !is_ascii_upper(subject.front()) ||
            clause.find('`') != clause.npos || subject.find_first_of("_$") != subject.npos) return false;
        static const re2::RE2 category(
            R"((?i)^\s+(?:files?|formats?|languages?|scripts?|code|types?|extensions?|plugins?|modules?|objects?|clients?|requests?|responses?|payloads?|documents?|expressions?|values?|fields?)\b)");
        return re2::RE2::PartialMatch(clause.substr(subject.data() - clause.data() + subject.size()), category);
    }();
    const bool descriptive = intent == QuestionIntent::implementation && (subject.empty() || modifier);
    if (!operation && !workspace_configuration && !preference.prefers_files() && preference.declarations.empty() &&
        (intent == QuestionIntent::implementation || intent == QuestionIntent::definition ||
         (intent == QuestionIntent::literal && distinct_paths_first)) && terms.size() >= 2) {
        const bool constraint = intent == QuestionIntent::literal && source_question_constraint(query);
        passage_query.emplace(raw, query, descriptive, constraint);
        if (passage_query->active() || passage_query->concepts().active() || passage_query->has_constraint() ||
            passage_query->has_operation())
            preference.passages = &*passage_query;
    }
    if (allow_graph && descriptive)
        preference.owner_index = &terminology;
    if (allow_graph && preference.passages && preference.passages->concepts().active()) {
        preference.terminology = terminology.select(*preference.passages);
        preference.graph = current_graph;
    } else if (preference.owner_index && passage_query) {
        preference.terminology = terminology.short_name(*passage_query);
        if (preference.terminology) preference.passages = &*passage_query;
    }
    deferred_condition = eligible && !request && !incoming_terms && intent == QuestionIntent::condition &&
                         focus == SourceFocus::lexical && preference.declarations.empty();
    // A compound question can still ask for code even when it cannot
    // authorize a single graph direction. Only diversify lexical results.
    if (eligible && preference.target_file.empty() && clause.size() <= 512 && terms.size() >= 2 &&
        (intent == QuestionIntent::implementation || intent == QuestionIntent::definition ||
         intent == QuestionIntent::callers || intent == QuestionIntent::callees || intent == QuestionIntent::condition)) {
        static const re2::RE2 other_focus(
            R"((?i)\b(docs?|documentation|documented|guides?|examples?|samples?|tutorials?|tests?|specs?|mocks?|fixtures?|changelog|release notes|without|excluding|except|never|not|avoid|cannot)\b|n't)");
        preference.balance_code = !re2::RE2::PartialMatch(query, other_focus);
    }
    if (preference.balance_code && preference.passages && descriptive && !incoming_terms && !request)
        preference.actions.prepare(*preference.passages, clause);
    if (preference.balance_code && intent == QuestionIntent::implementation && !request &&
        !incoming_terms && !preference.actions.active() && distinct_paths_first && passage_query &&
        clause.find_first_of("/\\_`#\"'") == clause.npos && clause.find("::") == clause.npos) {
        preference.separate_owners = passage_query->multi_operation(clause);
        // One compound can qualify a client or stand for an unresolved
        // subject in a question spanning multiple operations.
        static const re2::RE2 family(
            R"(\b([A-Z][A-Za-z0-9]*[a-z][A-Z][a-z][A-Za-z0-9]*)\s+(?i:calls?|clients?|requests?|connections?|drivers?|adapters?|libraries|library|transports?|operations?|(execute|send|handle|run|receive|build))\b)");
        auto rest = clause;
        std::string_view word, verb;
        if (re2::RE2::FindAndConsume(&rest, family, &word, &verb) && word.size() >= 5 && word.size() <= 64 &&
            !re2::RE2::PartialMatch(rest, family) && (word.data() == clause.data() || word.data()[-1] != '.') &&
            (verb.empty() || (preference.separate_owners && word == subject))) {
            preference.family = to_lower(std::string(word));
            preference.family_verb = to_lower(std::string(verb));
        }
        if (preference.separate_owners) {
            static const re2::RE2 bounded(
                R"((?i)\b(?:size|length|body|buffer|payload|bytes?|messages?|responses?|requests?)\s+(?:size\s+)?limits?\b)");
            preference.size_guard = re2::RE2::PartialMatch(clause, bounded);
        }
    }
    if (eligible && !subject.empty() && !modifier && intent == QuestionIntent::implementation &&
        preference.target_file.empty() && preference.declarations.empty() && !incoming_terms)
        preference.unbound_name = subject;
}

void SourceQueryPlan::prepare_condition(sqlite3* raw, const std::string& query) {
    std::string_view clause = query;
    if (!deferred_condition) {
        // A leading source identifier is a constraint, not part of the
        // question. Keep the original lookup and its file order intact.
        // A PascalCase identifier can also be the name of a function.
        // Keep any resolved component or relation on its existing route.
        if (input.intent != QuestionIntent::lookup || context_intent != input.intent || input.incoming_terms ||
            input.operation || input.workspace_configuration || !preference.declarations.empty() ||
            (input.focus != SourceFocus::lexical && input.focus != SourceFocus::named)) return;
        static const re2::RE2 prefix(R"(^\s*([a-zA-Z_]\w{1,79}):\s+((?i:when)\s+.+)$)");
        std::string_view name;
        if (!re2::RE2::FullMatch(query, prefix, &name, &clause)) return;
        SourceTokenizer tokenizer(raw, SourceTokenizer::Mode::literal);
        std::vector<std::string> tokens;
        tokenizer.each(clause, [&](auto word, auto, auto) { tokens.emplace_back(word); });
        if (source_question_intent(tokens) != QuestionIntent::condition) return;
        preference.branches.requested_owner = name;
    }
    passage_query.emplace(raw, clause, true, false);
    if (passage_query->concepts().active() && passage_query->seeks_guard()) {
        preference.condition = &*passage_query;
        preference.branches.complement = true;
    }
}

void SourceQueryPlan::prepare_context(sqlite3* raw, const std::string& query, const SourceTerminology& terminology) {
    // The explicit label can locate a short definition even if the
    // comparison uses only local names. Never change the lexical route.
    if (preference.condition && !preference.branches.requested_owner.empty())
        preference.branches.exact_owner = terminology.exact_declaration(raw, preference.branches.requested_owner);
    // A mixed-case token can describe a protocol or data format. Without
    // a bound declaration keep its literal ranking, but let an overlapping
    // implementation supply missing context for a question about a check.
    if (!preference.unbound_name.empty() && query.size() <= 512) {
        SourcePassageQuery description(raw, query, true, false);
        if (description.seeks_guard()) passage_query.emplace(std::move(description));
    }
    if (context_intent == QuestionIntent::implementation && passage_query && preference.declarations.empty() &&
        preference.target_file.empty() &&
        (passage_query->multi_operation(query) || preference.actions.active()))
        preference.operations = &*passage_query;
    // A named definition bypasses lexical ranking. Its implementation
    // still needs the original operands when choosing a second excerpt.
    if (context_intent == QuestionIntent::implementation && !input.incoming_terms &&
        !input.operation && !input.workspace_configuration && !preference.prefers_files()) {
        if (!passage_query) passage_query.emplace(raw, query, false, false);
        preference.passages = &*passage_query;
        preference.owner_index = &terminology;
    }
    // Preserve the lexical shortlist for a condition far from its declaration.
    if (!deferred_condition) return;
    if (!passage_query) passage_query.emplace(raw, query, true, false);
    if (passage_query->concepts().active()) {
        preference.passages = &*passage_query;
        preference.owner_index = &terminology;
        context_intent = QuestionIntent::implementation;
    }
}
} // namespace shin::context
