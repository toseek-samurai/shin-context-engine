#include "source_query_terms.h"
#include "source_relations.h"
#include "context_internal.h"
#include <re2/re2.h>

namespace shin::context {
namespace {
bool stop_word(const std::string& term) {
    if (is_query_stop_word(term)) return true;
    static constexpr auto words = std::to_array<std::string_view>({
        "happen", "happens", "happening"
    });
    return std::find(words.begin(), words.end(), term) != words.end();
}

bool identifier_contains_word(std::string_view name, std::string_view word) {
    for (std::size_t begin = 0; begin < name.size();) {
        if (!is_ascii_alnum(name[begin])) { ++begin; continue; }
        auto end = begin + 1;
        while (end < name.size() && is_ascii_alnum(name[end]) && !identifier_word_boundary(name, end)) ++end;
        const auto part = name.substr(begin, end - begin);
        if (part.size() == word.size() && std::equal(part.begin(), part.end(), word.begin(),
            [](unsigned char ch, unsigned char expected) { return ascii_lower(ch) == expected; })) return true;
        begin = end;
    }
    return false;
}
}

std::vector<std::string> source_query_terms(const std::vector<std::string>& distinct,
                                            const std::vector<std::string>& ordered) {
    std::vector<std::string> result;
    for (const auto& word : distinct)
        if (distinct.size() == 1 || !stop_word(word)) result.push_back(word);

    // Match adjacent words before stop-word removal. Retain every original
    // search term and keep expansion independent of the file-diversity gate.
    struct Pair { std::string_view first, second, hint; };
    static constexpr auto pairs = std::to_array<Pair>({
        {"ant", "design", "antd"}, {"material", "ui", "mui"},
        {"sha", "256", "sha256"}, {"sha", "512", "sha512"},
        {"check", "sum", "checksum"}, {"time", "out", "timeout"},
        {"file", "name", "filename"}, {"web", "hook", "webhook"},
        {"call", "back", "callback"}, {"sign", "in", "login"},
        {"sign", "out", "logout"}, {"log", "in", "login"}, {"log", "out", "logout"}
    });
    for (std::size_t i = 1; i < ordered.size(); ++i)
        for (const auto& pair : pairs)
            if (ordered[i - 1] == pair.first && ordered[i] == pair.second)
                append_unique_string(result, std::string(pair.hint));
    return result;
}

SourceFocus source_query_focus(std::string_view query, const std::vector<std::string>& terms, bool incoming) {
    const auto any = [&](std::initializer_list<std::string_view> choices) {
        return std::any_of(choices.begin(), choices.end(), [&](auto word) {
            return std::find(terms.begin(), terms.end(), word) != terms.end();
        });
    };
    if (any({"docs", "readme", "handbook"})) return SourceFocus::documentation;
    if (any({"guide", "guides", "manual", "manuals"})) {
        static const re2::RE2 requested(R"((?i)\b(?:which|what|in)\s+(?:the\s+)?(?:guides?|manuals?)\b)");
        if (re2::RE2::PartialMatch(query, requested)) return SourceFocus::documentation;
    }
    if (any({"documentation"})) {
        // A transformation can consume or produce documentation. A request
        // to read documentation about the same operation keeps file focus.
        static const re2::RE2 data(
            R"((?i:\b(?:source|code)\s+(?:and|or)\s+documentation\b|\bdocumentation\s+(?:and|or)\s+(?:source|code)\b|\binto\s+(?:\w+\s+){0,4}documentation\b))");
        static const re2::RE2 processing(
            R"((?i:\b(?:decode|deserialize|convert|transform|parse|scan|index|search|look\s+up)\w*\b))");
        if (incoming || !re2::RE2::PartialMatch(query, data) || !re2::RE2::PartialMatch(query, processing))
            return SourceFocus::documentation;
    }
    // Distinguish the requested evidence from a passing mention of tests.
    // Explicit paths, exclusions and questions about test tooling keep
    // their existing lexical or scoped routes.
    if (!incoming && query.size() <= 512 && query.find_first_of("/\\`") == query.npos &&
        !any({"not", "never", "without", "excluding", "except", "avoid"})) {
        static const re2::RE2 scoped_or_negative(
            R"((?i)\b(?:not|never|without|excluding|except|avoid)\b|n't|::|[A-Za-z_$]\w*\.[A-Za-z_$])");
        static const re2::RE2 request(
            R"((?i)^\s*(?:please\s+)?(?:which|what|where (?:is|are)|find|show(?: me)?|list|locate)\s+(?:(?:the|our|existing|automated|regression|functional|smoke|acceptance)\s+)*(?:(unit|integration|end-to-end|e2e|playwright|browser)\s+)?(?:tests?|specs?)\b)");
        static const re2::RE2 tooling(
            R"((?i)^\s+(?:calls?|invokes?|runner|command|config(?:uration)?|framework|fixtures?|helpers?|suite|environment|harness|setup|data|utilities|infrastructure)\b)");
        auto rest = query;
        std::string_view kind;
        if (re2::RE2::Consume(&rest, request, &kind) && !re2::RE2::PartialMatch(rest, tooling) &&
            !re2::RE2::PartialMatch(rest, scoped_or_negative)) {
            if (kind.empty()) return SourceFocus::tests;
            const auto target = to_lower(std::string(kind));
            if (target == "unit") return SourceFocus::unit_tests;
            if (target == "integration") return SourceFocus::integration_tests;
            return SourceFocus::end_to_end_tests;
        }
    }
    if (any({"css", "scss", "sass", "stylesheet", "stylesheets", "styles"})) return SourceFocus::styles;
    const bool ui = any({"ui", "tsx", "jsx", "react", "antd", "mui"});
    const bool shared = any({"shared", "common", "reusable", "reuse", "reused"});
    const bool component = any({"component", "components", "widgets", "widget", "controls", "control"});
    if ((shared && (component || ui)) || (ui && component)) return SourceFocus::components;
    // A single-word name such as Button is also useful in a usage question.
    // Only case-sensitive identifiers backed by JSX sites will be promoted.
    bool capitalized = false;
    for (std::size_t i = 0; i < query.size(); ++i) {
        if (!i || !is_ascii_alnum(query[i - 1])) {
            capitalized = is_ascii_upper(query[i]);
            if (capitalized && (terms.size() == 1 || (incoming && i > 0))) return SourceFocus::named;
        } else if (capitalized && is_ascii_lower(query[i - 1]) && is_ascii_upper(query[i])) {
            return SourceFocus::named;
        }
    }
    return SourceFocus::lexical;
}

bool source_documentation_path(std::string_view path) {
    return path.ends_with(".md") || path.ends_with(".mdx") || path.ends_with(".mdc") || path.ends_with(".markdown") ||
           path.ends_with(".adoc") || path.ends_with(".rst");
}

bool source_implementation_candidate(const std::string& path) {
    // This affects only the additional implementation candidates. The exact
    // lexical list keeps examples, test cases and unrecognized file types.
    const std::string_view filename = std::string_view(path).substr(path.rfind('/') + 1);
    return !source_documentation_path(path) && !test_source_path(path) && !filename.starts_with("test_") &&
           filename != "LICENSE" && filename != "NOTICE";
}

bool test_focus(SourceFocus focus) {
    return focus == SourceFocus::tests || focus == SourceFocus::unit_tests ||
           focus == SourceFocus::integration_tests || focus == SourceFocus::end_to_end_tests;
}

int test_path_priority(SourceFocus focus, const std::string& path) {
    if (!test_focus(focus) || source_documentation_path(path)) return 0;
    const auto lower = to_lower(path);
    const auto name = std::string_view(lower).substr(lower.rfind('/') + 1);
    const auto segment = [&](std::string_view part) {
        return lower.starts_with(part) || lower.find("/" + std::string(part)) != lower.npos;
    };
    const bool integration_dir = segment("integrationtest/") || segment("integrationtests/") ||
        segment("integration-test/");
    const bool integration = integration_dir ||
        segment("integration/") || name.find("integrationtest") != name.npos ||
        name.find(".integration.") != name.npos;
    const bool e2e = segment("e2e/") || segment("playwright/") || name.find(".e2e.") != name.npos;
    const bool browser = e2e || name.find(".browser.") != name.npos;
    const bool named = name.starts_with("test_") || name.ends_with("_test.go") ||
        name.find(".spec.") != name.npos || name.find(".test.") != name.npos ||
        test_source_path(path.substr(path.rfind('/') + 1));
    if (!named && !integration_dir && !e2e && !test_source_path(path)) return 0;
    const bool match = (focus == SourceFocus::integration_tests && integration) ||
        (focus == SourceFocus::end_to_end_tests && browser) ||
        (focus == SourceFocus::unit_tests && !integration && !browser && named);
    return 1 + named + 2 * match + (focus == SourceFocus::end_to_end_tests && e2e);
}

int SourcePreference::file_priority(const std::string& path) const {
    return test_focus(focus) ? test_path_priority(focus, path) : prefers_path(path);
}

bool SourcePreference::prefers_path(std::string_view path) const {
    if (focus == SourceFocus::styles)
        return path.ends_with(".css") || path.ends_with(".scss") || path.ends_with(".sass") || path.ends_with(".less");
    if (focus == SourceFocus::documentation) return source_documentation_path(path);
    return false;
}

namespace {
// Prefer a named application or module over a more frequently used
// declaration with the same name in a sibling package.
int path_hint(std::string_view query, std::string_view path) {
    const auto first = path.find('/');
    if (first == path.npos) return 0;
    const auto second = path.find('/', first + 1);
    return second != path.npos && mentions_identifier(query, path.substr(0, second));
}
} // namespace

std::vector<DeclarationTarget> component_targets(const SourceGraph& graph, SourceFocus focus, std::string_view query,
                                               const std::vector<std::string>& terms, std::string_view file) {
    // A single line can have more than one named owner. The compact
    // query still counts lines, while inspection preserves each owner.
    struct Usage {
        const GraphLink* declaration = nullptr;
        std::string_view last_file;
        int last_line = 0;
        std::size_t count = 0;
        std::size_t sites = 0;
    };
    constexpr auto controls = std::to_array<std::string_view>({
        "table", "dialog", "filter", "toolbar", "button", "form", "input", "select",
        "picker", "menu", "title", "tab", "list", "modal", "chart", "grid", "panel", "field"
    });
    std::vector<std::string_view> topics;
    for (const auto& word : terms) {
        std::string_view term(word);
        if (term.ends_with('s')) term.remove_suffix(1);
        if (std::find(controls.begin(), controls.end(), term) == controls.end()) continue;
        topics.push_back(term);
        if (term == "dialog") topics.push_back("modal");
        if (term == "modal") topics.push_back("dialog");
    }
    // Retain only the best declaration per file and only four files.
    // Ties follow the graph's stable path and declaration ordering.
    std::vector<DeclarationTarget> result;
    bool named = false;
    for (const auto& [path, incoming] : graph.incoming) {
        if (!file.empty() && path != file) continue;
        std::map<std::string_view, Usage> uses;
        for (const auto index : incoming) {
            const auto& link = graph.links.at(index);
            if (!jsx_usage_site(link) || (link.path == path && focus != SourceFocus::named)) continue;
            auto& use = uses[link.target];
            use.declaration = &link;
            // Resolved links are ordered by consumer path, then line.
            if (use.last_file != link.path || use.last_line != link.line) ++use.sites;
            if (use.last_file != link.path) ++use.count;
            use.last_file = link.path;
            use.last_line = link.line;
        }
        for (const auto& [name, use] : uses) {
            // In broad prose, "Table" or "Form" may simply name the topic.
            const bool exact = (focus == SourceFocus::named ||
                std::adjacent_find(name.begin(), name.end(), [](char a, char b) {
                    return is_ascii_lower(a) && is_ascii_upper(b);
                }) != name.end()) && mentions_identifier(query, name);
            if (!exact && (focus == SourceFocus::named || named)) continue;
            if (exact && !named) {
                named = true;
                result.clear();
            }
            if (!exact && !topics.empty() &&
                std::none_of(topics.begin(), topics.end(), [&](auto word) { return identifier_contains_word(name, word); }))
                continue;
            auto duplicate = std::find_if(result.begin(), result.end(), [&](const auto& row) { return row.path == path; });
            if (duplicate != result.end()) {
                if (duplicate->consumers >= use.count) continue;
                result.erase(duplicate);
            }
            const auto preferred = exact ? path_hint(query, path) : 0;
            const auto position = std::find_if(result.begin(), result.end(), [&](const auto& row) {
                const auto explicit_path = exact ? path_hint(query, row.path) : 0;
                return preferred != explicit_path ? preferred : row.consumers < use.count;
            });
            if (position == result.end() && result.size() == 4) continue;
            result.insert(position, DeclarationTarget{path, std::string(name), use.declaration->target_start_line,
                                                     use.declaration->target_end_line, use.count, use.sites,
                                                     focus == SourceFocus::named ? UsageKind::jsx : UsageKind::shared_jsx});
            if (result.size() > 4) result.pop_back();
        }
    }
    return result;
}

std::vector<std::string> source_query_compound_identifiers(std::string_view query) {
    // unicode61 splits both the query and the indexed source on underscores.
    // A quoted compound preserves adjacent components as one ranking signal.
    constexpr std::size_t maximum = 8;
    const auto identifier_byte = [](unsigned char byte) { return is_ascii_alnum(byte) || byte == '_'; };
    std::vector<std::string> phrases;
    for (std::size_t at = 0; at < query.size() && phrases.size() < maximum;) {
        if (!identifier_byte(static_cast<unsigned char>(query[at]))) { ++at; continue; }
        const auto begin = at++;
        while (at < query.size() && identifier_byte(static_cast<unsigned char>(query[at]))) ++at;
        const auto word = query.substr(begin, at - begin);
        const auto first = word.find_first_not_of('_');
        if (first == std::string_view::npos) continue;
        const auto symbol = word.substr(first, word.find_last_not_of('_') - first + 1);
        if (is_ascii_digit(static_cast<unsigned char>(symbol.front())) || symbol.size() > 128 ||
            symbol.find('_') == std::string_view::npos) continue;
        std::string phrase;
        for (unsigned char byte : symbol) {
            if (byte == '_') {
                if (phrase.back() != ' ') phrase += ' ';
            } else phrase += static_cast<char>(ascii_lower(byte));
        }
        append_unique_string(phrases, phrase);
    }
    return phrases;
}

bool source_query_distinct_paths_first(const std::vector<std::string>& tokens) {
    // Count the original vocabulary, before compound hints expand the search terms.
    return std::count_if(tokens.begin(), tokens.end(), [](const auto& token) { return !stop_word(token); }) >= 4;
}

bool source_query_workspace_configuration(const std::vector<std::string>& tokens) {
    const auto contains_any = [&](const auto& values) {
        return std::any_of(values.begin(), values.end(), [&](std::string_view term) {
            return std::find(tokens.begin(), tokens.end(), term) != tokens.end();
        });
    };
    constexpr auto workspace = std::to_array<std::string_view>({
        "workspace", "workspaces", "monorepo"
    });
    constexpr auto configuration = std::to_array<std::string_view>({
        "build", "package", "packages", "manifest", "configuration", "config", "root"
    });
    constexpr auto tests = std::to_array<std::string_view>({
        "vitest", "jest", "playwright", "pytest", "ctest", "test", "tests", "testing"
    });
    return contains_any(workspace) && contains_any(configuration) && !contains_any(tests);
}

std::optional<SourceOperationQuery> source_operation_query(const std::vector<std::string>& tokens) {
    const auto has = [&](std::string_view word) {
        return std::find(tokens.begin(), tokens.end(), word) != tokens.end();
    };
    const auto has_any = [&](const auto& words) { return std::any_of(words.begin(), words.end(), has); };
    constexpr auto edit = std::to_array<std::string_view>({"save", "update", "persist"});
    constexpr auto approval = std::to_array<std::string_view>({"approve", "approval"});
    if (has_any(edit) && has_any(approval)) return SourceOperationQuery{SourceOperationQuery::Kind::approval, {}};
    constexpr auto dispatch = std::to_array<std::string_view>({"consume", "consumes", "dispatch", "dispatches", "handle", "handles"});
    if ((!has("event") && !has("events")) || !has_any(dispatch)) return std::nullopt;
    constexpr auto generic = std::to_array<std::string_view>({
        "dispatch", "dispatches", "consume", "consumes", "handle", "handles", "handler", "handlers", "flow", "service"
    });
    std::vector<std::string> topics;
    for (const auto& token : tokens) {
        if (stop_word(token) || std::find(generic.begin(), generic.end(), token) != generic.end()) continue;
        append_unique_string(topics, token == "events" ? "event" : token);
    }
    if (topics.size() < 3) return std::nullopt;
    return SourceOperationQuery{SourceOperationQuery::Kind::event_dispatch, std::move(topics)};
}

bool source_fragment_matches_operation(const SourceOperationQuery& query, std::string_view text) {
    static const re2::RE2 member_call(R"(\b([A-Za-z_$][A-Za-z0-9_$.]*\.[A-Za-z_$][A-Za-z0-9_$]*)[ \t]*\()");
    re2::StringPiece calls(text.data(), text.size()), callee;
    if (query.kind == SourceOperationQuery::Kind::approval) {
        constexpr auto edits = std::to_array<std::string_view>({"save", "update", "persist", "modify"});
        while (re2::RE2::FindAndConsume(&calls, member_call, &callee)) {
            if (std::any_of(edits.begin(), edits.end(), [&](auto word) { return identifier_contains_word(callee, word); }))
                return true;
        }
        static const re2::RE2 write_method(R"((?i:\bmethod[ \t]*[:=][ \t]*["']?(?:post|put|patch)\b))");
        // Data-driven UI actions can carry the approved state in a request
        // body without making a literal method call in the same fragment.
        return re2::RE2::PartialMatch(text, write_method) && identifier_contains_word(text, "body") &&
            identifier_contains_word(text, "status") && identifier_contains_word(text, "approval");
    }
    const auto matches = [&](std::string_view name) {
        return std::count_if(query.topics.begin(), query.topics.end(),
            [&](const auto& word) { return identifier_contains_word(name, word); });
    };
    while (re2::RE2::FindAndConsume(&calls, member_call, &callee)) {
        if (matches(callee) < 2) continue;
        static const re2::RE2 identifier(R"(([A-Za-z_$][A-Za-z0-9_$]*))");
        re2::StringPiece input(text.data(), text.size()), name;
        // A typed event combines the subject and the event in one identifier.
        // An import list alone or a callback for a different event lacks this evidence.
        while (re2::RE2::FindAndConsume(&input, identifier, &name))
            if (identifier_contains_word(name, "event") && matches(name) >= 3) return true;
        return false;
    }
    return false;
}

// "How ... without ..." can describe an implementation constraint.
// Keep the literal route for negation and never infer callers or usages.
bool source_question_constraint(std::string_view question) {
    static const re2::RE2 form(R"((?i:^\s*(?:how|where)\s+[^?]+\s+without\s+[a-z]))");
    static const re2::RE2 exclusion(R"((?i:\b(?:not|never|except|excluding|no|avoid|call(?:s|ing|ed)?|invok(?:e[sd]?|ing)|us(?:e[sd]?|ing)|referenc(?:e[sd]?|ing)|import(?:s|ed|ing)?)\b|n't))");
    return re2::RE2::PartialMatch(question, form) && !re2::RE2::PartialMatch(question, exclusion);
}

QuestionIntent source_question_intent(const std::vector<std::string>& words) {
    using Intent = QuestionIntent;
    if (words.size() < 2) return Intent::lookup;
    const auto has = [&](std::initializer_list<std::string_view> choices) {
        return std::any_of(words.begin(), words.end(), [&](std::string_view word) {
            return std::find(choices.begin(), choices.end(), word) != choices.end();
        });
    };
    const auto adjacent = [&](std::string_view a, std::string_view b) {
        return std::adjacent_find(words.begin(), words.end(), [&](const auto& l, const auto& r) {
            return l == a && r == b;
        }) != words.end();
    };
    // Negation is not proof of non-use. Leave exclusions and mixed requests
    // to ordinary lexical retrieval rather than returning positive counts.
    const bool negated = std::adjacent_find(words.begin(), words.end(), [](const auto& word, const auto& next) {
        static constexpr auto contractions = std::to_array<std::string_view>({
            "doesn", "don", "isn", "can", "couldn", "wouldn", "shouldn", "won",
            "aren", "didn", "hasn", "haven", "wasn", "weren"
        });
        return next == "t" && std::find(contractions.begin(), contractions.end(), word) != contractions.end();
    }) != words.end();
    if (has({"not", "never", "without", "except", "excluding"}) || negated) return Intent::literal;
    if (has({"definition", "defined", "declared", "declaration", "implemented", "implements"}))
        return Intent::definition;
    // A quantified callback is an operand of a limit check, not necessarily
    // a request for sites that pass a function value.
    const bool passing = has({"passed", "pass", "passes", "supplied", "provided", "receive", "receives", "takes"});
    const bool measured = adjacent("callback", "limit") || adjacent("callback", "budget") ||
                          adjacent("callback", "count") || adjacent("callback", "threshold");
    const bool counted = !passing && (measured || (has({"callbacks"}) &&
        has({"many", "count", "number", "limit", "budget", "maximum", "exceeds", "threshold"})));
    if ((!counted && has({"callback", "callbacks"})) || adjacent("call", "back") ||
        (passing && has({"prop", "props", "argument", "arguments", "handler", "parameter", "listener"})))
        return Intent::callback;

    // Who calls X? vs What does X call? In passive forms the agent
    // follows "by". Keep the two directions separate even for local calls.
    const bool ends_by = words.back() == "by";
    // In "how does X compute values used by Y?", the passive clause
    // describes the values. Keep "how is X used?" and "get used" as usage.
    const auto first = words.front() == "please" ? 1U : 0U;
    const bool active_question = words.size() > first + 2 &&
        (words[first] == "how" || words[first] == "where") &&
        (words[first + 1] == "does" || words[first + 1] == "do" || words[first + 1] == "did");
    bool passive = false, usage_predicate = false;
    for (std::size_t i = 0; i < words.size(); ++i) {
        const auto& word = words[i];
        if (word == "render") usage_predicate = true;
        if (word != "used" && word != "called" && word != "rendered" &&
            word != "invoked" && word != "referenced") continue;
        const bool by = i + 1 < words.size() && words[i + 1] == "by";
        if (active_question && by && i >= first + 5 && i + 2 < words.size() &&
            words[i - 1] != "get" && words[i - 1] != "be" && words[i - 1] != "is" && words[i - 1] != "are")
            continue;
        usage_predicate = true;
        if (by && (word == "called" || word == "invoked")) passive = true;
    }
    // In "during a network call" the last word describes the context.
    // Preserve any actual relation verb earlier in the question.
    const auto relation_verb = [&](std::string_view word) {
        const auto found = std::find(words.begin(), words.end(), word);
        if (found == words.end()) return false;
        if (found + 1 != words.end()) return true;
        for (std::size_t n = 3; n <= 5 && n <= words.size(); ++n) {
            const auto& when = words[words.size() - n];
            const auto& article = words[words.size() - n + 1];
            if ((when == "during" || when == "before" || when == "after") &&
                (article == "a" || article == "an" || article == "the")) return false;
        }
        return true;
    };
    const bool outgoing = has({"callee", "callees"}) || (passive && !ends_by) ||
        (has({"does", "do"}) && has({"what", "which"}) && (relation_verb("call") || has({"invoke"})));
    // Singular "reference" can name a value within a noun phrase.
    // A plural subject in "which functions reference ..." remains a verb.
    const bool reference_verb = has({"reference"}) && !adjacent("a", "reference") &&
        !adjacent("the", "reference") && !adjacent("reference", "from") &&
        !adjacent("reference", "to") && !adjacent("reference", "for") && words.back() != "reference";
    // In "what happens to the caller?" the caller is a participant in
    // the operation. An explicit subject ("the caller of X") still asks
    // for an incoming edge.
    const auto before_article = words.size() < 3 ? std::string_view{} : std::string_view(words[words.size() - 3]);
    const bool recipient = before_article == "to" || before_article == "for" ||
                           before_article == "from" || before_article == "by";
    const bool participant = (words.back() != "caller" || recipient) &&
        (adjacent("the", "caller") || adjacent("a", "caller")) &&
        !adjacent("caller", "of") && !adjacent("caller", "for");
    // A trailing capability clause ("a value the reader can use") names
    // no call target. A named object after the verb retains its direction.
    const bool capability = words.back() == "use" &&
        (adjacent("can", "use") || adjacent("could", "use") || adjacent("may", "use"));
    // An import can be the object being processed. In particular, in
    // "what stops imports from ..." the main verb is not "imports".
    const bool import_verb = (relation_verb("import") && !adjacent("an", "import") && !adjacent("the", "import")) ||
        (has({"imports"}) && !(adjacent("imports", "from") &&
          has({"stop", "stops", "prevent", "prevents", "keep", "keeps", "block", "blocks"})));
    const bool incoming = (!participant && has({"caller"})) || has({"callers", "callsites", "dependents", "usages"}) ||
        adjacent("call", "site") || adjacent("call", "sites") ||
        (has({"who", "what", "which"}) && (reference_verb || import_verb || has({"calls", "uses", "references", "invokes",
             "invoke", "render", "renders"}) || relation_verb("call") ||
             (relation_verb("use") && !passive && !capability)) && !has({"does", "do"})) ||
        (has({"where", "who", "how"}) && usage_predicate);
    if (incoming && outgoing) return Intent::literal;
    if (outgoing) return Intent::callees;
    if (incoming) return Intent::callers;
    if (has({"where", "how", "which", "what"}) || words.front() == "why") return Intent::implementation;
    // "When does ..." asks for a condition in the implementation. A bare
    // keyword such as "when" in a search expression needs no extra route.
    const bool when = words[first] == "when";
    if (words.size() >= first + (when ? 4 : 5) && !has({"cannot"})) {
        static constexpr auto openings = std::to_array<std::string_view>({
            "can", "could", "would", "will", "might", "may", "should", "do", "does", "did",
            "is", "are", "was", "were", "has", "have"
        });
        if (words[first] == "who" ||
            std::find(openings.begin(), openings.end(), words[first + when]) != openings.end())
            return when ? Intent::condition : Intent::implementation;
    }
    // An imperative can ask for an implementation without a question word.
    // Keep unstructured keyword searches on their existing lookup route.
    if (words.size() >= first + 4 && (words[first] == "locate" || words[first] == "explain" ||
        words[first] == "find" || words[first] == "show" || words[first] == "describe") &&
        has({"a", "an", "the", "me", "that", "when"})) return Intent::implementation;
    return Intent::lookup;
}

// A member or literal route can distinguish the requested operation from
// the signature and other operations in a large definition.
std::vector<std::string> source_query_anchors(std::string_view query) {
    static const re2::RE2 marker(R"(([a-zA-Z_][a-zA-Z_0-9]*(?:\.[a-zA-Z_][a-zA-Z_0-9]*)+|/[a-zA-Z0-9_/-]+))");
    re2::StringPiece input(query.data(), query.size()), match;
    std::vector<std::string> result;
    while (result.size() < 8 && re2::RE2::FindAndConsume(&input, marker, &match)) {
        if (match.size() > 128) continue;
        append_unique_string(result, std::string(match));
    }
    return result;
}
} // namespace shin::context
