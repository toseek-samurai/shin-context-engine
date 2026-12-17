#include "source_query_terms.h"
#include "source_relations.h"
#include "context_internal.h"
#include <re2/re2.h>

namespace shin::context {
namespace {
bool stop_word(const std::string& term) {
    if (is_query_stop_word(term)) return true;
    static constexpr auto words = std::to_array<std::string_view>({
        "happen", "happens", "happening", "в", "во", "где", "да", "для", "до", "его", "ее", "её",
        "если", "же", "за", "зачем", "и", "из", "или", "их", "к", "как", "какая", "какие", "какой",
        "когда", "который", "ли", "между", "может", "на", "над", "наш", "не", "но", "о", "об",
        "от", "перед", "по", "под", "после", "почему", "при", "про", "с", "со", "так", "то",
        "у", "уже", "что", "чтобы", "это", "этот"
    });
    return std::find(words.begin(), words.end(), term) != words.end();
}

struct Concept { std::string_view stem, english; };
// General software vocabulary only: no repository names, paths, symbols or
// evaluation questions. A finite hint lexicon is not a sentence translator.
// Match a whole word or a reviewed inflection, never an arbitrary prefix.
constexpr auto concepts = std::to_array<Concept>({
    {"общ", "shared"}, {"переиспользуем", "reusable"}, {"компонент", "component"},
    {"контрол", "control"}, {"виджет", "widget"}, {"диалог", "dialog"},
    {"кнопк", "button"}, {"форм", "form"}, {"документаци", "documentation"},
    {"абсолютн", "absolute"}, {"актуальн", "current freshness"}, {"архив", "archive"},
    {"асинхронн", "asynchronous"}, {"атрибут", "attribute"}, {"баз", "database"},
    {"байт", "byte"}, {"блокиров", "lock block"}, {"буфер", "buffer"},
    {"верси", "version"}, {"ветк", "branch"}, {"восстанов", "restore resume recover"},
    {"вход", "input"}, {"выход", "output"}, {"вызов", "call invoke"},
    {"готов", "ready"}, {"границ", "boundary"}, {"данн", "data"},
    {"добав", "add append"}, {"документ", "document"}, {"доступ", "access"},
    {"зависим", "dependency"}, {"загруз", "load"}, {"задач", "task"},
    {"запис", "record write"}, {"запрос", "query request"}, {"измен", "change"},
    {"идентификатор", "identifier identity"}, {"индекс", "index"}, {"исключ", "exception exclude"},
    {"исходник", "source"}, {"кандидат", "candidate"}, {"клиент", "client"},
    {"ключ", "key"}, {"код", "code"}, {"количеств", "count"}, {"команд", "command"},
    {"конфигурац", "configuration config"}, {"контур", "outline border"}, {"кэш", "cache"}, {"кеш", "cache"},
    {"лимит", "limit budget"}, {"лог", "log"}, {"маршрут", "route"},
    {"метод", "method"}, {"модел", "model"}, {"нормализ", "normalize"},
    {"обнов", "update refresh"}, {"объект", "object"}, {"огранич", "limit bound"},
    {"отдельн", "independent separate"}, {"отмен", "cancel"}, {"очеред", "queue"},
    {"ошиб", "error failure"}, {"памят", "memory"}, {"параметр", "parameter"},
    {"парол", "password"}, {"повтор", "repeat reuse retry"}, {"поиск", "search query retrieval"},
    {"поисков", "search query retrieval"}, {"полн", "full complete"}, {"пользовател", "user"},
    {"поток", "thread stream"}, {"прав", "permission"}, {"провер", "check verify validate"},
    {"процесс", "process"}, {"пут", "path"}, {"раздел", "separate"},
    {"размер", "size"}, {"разметк", "markup html"}, {"разреш", "allow permit"},
    {"рамк", "border outline frame"}, {"результат", "result"},
    {"секрет", "secret"}, {"селектор", "selector"}, {"сесси", "session"}, {"сет", "network"},
    {"служб", "service"}, {"сним", "snapshot"}, {"событ", "event"},
    {"соедин", "connect"}, {"сохран", "save retain persist"}, {"состояни", "state"},
    {"стил", "style css"}, {"строк", "line row string"}, {"структур", "structure"}, {"схем", "schema"},
    {"счетчик", "count counter"}, {"счётчик", "count counter"}, {"таблиц", "table"},
    {"таймаут", "timeout"}, {"текст", "text"}, {"тест", "test"}, {"токен", "token"},
    {"удал", "remove delete"}, {"управ", "control manage"}, {"услов", "condition"},
    {"файл", "file"}, {"фильтр", "filter"}, {"фрагмент", "fragment chunk span"},
    {"фокус", "focus"}, {"функци", "function"}, {"целостност", "integrity"}, {"чита", "read"},
    {"читател", "reader"}, {"чтени", "read"}, {"шаблон", "template"}, {"шифр", "encrypt"},
    {"экспорт", "export"}, {"язык", "language"}
});

bool inflection(std::string_view suffix) {
    static constexpr auto endings = std::to_array<std::string_view>({
        "", "а", "я", "е", "ё", "и", "й", "о", "у", "ю", "ы", "ь", "ей", "ой", "ий",
        "ый", "ая", "яя", "ое", "ые", "ие", "ого", "его", "ому", "ему", "ом", "ем", "им",
        "ым", "ую", "юю", "ых", "их", "ыми", "ими", "ов", "ев", "ам", "ям", "ах", "ях",
        "ами", "ями", "ость", "ости", "остью", "ность", "ности", "нию", "ние", "ния", "ний",
        "нием", "нный", "нная", "нное", "нные", "нного", "нных", "нному", "нным", "нными",
        "ть", "т", "ет", "ют", "ит", "ят", "ется", "ются", "ится", "ятся", "ка", "ки", "ку",
        "кой", "ок", "ков", "кам", "ками", "ках", "ение", "ения", "ений", "ении", "ению",
        "ением", "енный", "енного", "енной", "енные", "енных", "енному", "енным", "енными",
        "ённый", "ённого", "ённой", "ённые", "ённых", "ённому", "ённым", "ёнными",
        "ляет", "ляют", "ляется", "ляются", "ление", "ления", "лении", "лениях", "лять",
        "яет", "яют", "яется", "яются", "ять", "ение", "ений", "енный",
        "ованный", "ованные", "ованных", "ованного", "ует", "уются", "овать", "ования",
        "ивает", "иваются", "ивание", "ивания"
    });
    return std::find(endings.begin(), endings.end(), suffix) != endings.end();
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

std::vector<std::string> source_query_terms(const std::vector<std::string>& tokens) {
    std::vector<std::string> result;
    for (const auto& token : tokens) {
        // A single token can name a code symbol even when it is an English stop word.
        if (tokens.size() > 1 && stop_word(token)) continue;
        append_unique_string(result, token);
        for (const auto& entry : concepts) {
            if (!token.starts_with(entry.stem) || !inflection(std::string_view(token).substr(entry.stem.size()))) continue;
            std::istringstream words{std::string(entry.english)};
            for (std::string word; words >> word;) append_unique_string(result, word);
            break;
        }
    }
    const auto has = [&](const char* term) { return std::find(tokens.begin(), tokens.end(), term) != tokens.end(); };
    if (has("ant") && has("design")) append_unique_string(result, "antd");
    if (has("material") && has("ui")) append_unique_string(result, "mui");
    return result;
}

bool mentions_identifier(std::string_view text, std::string_view name) {
    if (name.empty()) return false;
    const auto part = [](unsigned char c) { return is_ascii_alnum(c) || c == '_' || c == '$' || c >= 128; };
    for (auto at = text.find(name); at != std::string_view::npos; at = text.find(name, at + name.size())) {
        const auto end = at + name.size();
        if ((at == 0 || !part(text[at - 1])) && (end == text.size() || !part(text[end]))) return true;
    }
    return false;
}

SourceFocus source_query_focus(std::string_view query, const std::vector<std::string>& terms, bool incoming) {
    const auto any = [&](std::initializer_list<std::string_view> choices) {
        return std::any_of(choices.begin(), choices.end(), [&](auto word) {
            return std::find(terms.begin(), terms.end(), word) != terms.end();
        });
    };
    if (any({"docs", "documentation", "readme", "handbook"})) return SourceFocus::documentation;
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

bool SourcePreference::prefers_path(std::string_view path) const {
    if (focus == SourceFocus::styles)
        return path.ends_with(".css") || path.ends_with(".scss") || path.ends_with(".sass") || path.ends_with(".less");
    if (focus == SourceFocus::documentation)
        return path.ends_with(".md") || path.ends_with(".mdx") || path.ends_with(".mdc") || path.ends_with(".markdown") ||
               path.ends_with(".adoc") || path.ends_with(".rst");
    return false;
}

namespace {
// Prefer a named application or module over a more frequently used
// declaration with the same name in a sibling package.
int path_hint(std::string_view query, std::string_view path) {
    if (mentions_identifier(query, path)) return 2;
    const auto first = path.find('/');
    if (first == path.npos) return 0;
    const auto second = path.find('/', first + 1);
    return second != path.npos && mentions_identifier(query, path.substr(0, second));
}
}

std::vector<DeclarationTarget> component_targets(const SourceGraph& graph, SourceFocus focus, std::string_view query,
                                               const std::vector<std::string>& terms) {
    // A single line can have more than one named owner. The compact
    // query still counts lines, while inspection preserves each owner.
    struct Usage {
        const LinkRow* declaration = nullptr;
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

std::vector<DeclarationTarget> call_targets(const SourceGraph& graph, std::string_view query, UsageKind usage) {
    std::vector<DeclarationTarget> result;
    // A generic word in a question can also be the name of a very
    // popular function. Prefer an explicit owner path and code spelling
    // before ranking equally plausible targets by distinct consumers.
    const auto specificity = [](std::string_view s) {
        return s.find_first_of("_$") != s.npos || std::any_of(s.begin(), s.end(), is_ascii_upper);
    };
    std::pair<int, bool> best{-1, false};
    for (const auto& [path, incoming] : graph.incoming) {
        const LinkRow* first = nullptr;
        std::size_t consumers = 0, sites = 0;
        std::string_view previous;
        int previous_line = 0;
        for (auto i : incoming) {
            const auto& edge = graph.links[i];
            const bool matches = usage == UsageKind::function_value ? function_reference_kind(edge.kind)
                                                                     : edge.kind == "source-call";
            if (!matches || !edge.target_start_line || !mentions_identifier(query, edge.target)) continue;
            const auto rank = std::pair{path_hint(query, path), specificity(edge.target)};
            if (rank < best) continue;
            if (rank > best) {
                result.clear();
                best = rank;
                first = nullptr;
                consumers = sites = 0;
                previous = {};
            }
            if (!first) first = &edge;
            if (edge.target != first->target || edge.target_start_line != first->target_start_line) continue;
            if (previous != edge.path || previous_line != edge.line) ++sites;
            if (previous != edge.path) ++consumers;
            previous = edge.path;
            previous_line = edge.line;
        }
        if (!first) continue;
        const auto pos = std::find_if(result.begin(), result.end(), [&](const auto& other) {
            return consumers > other.consumers;
        });
        if (pos == result.end() && result.size() == 4) continue;
        result.insert(pos, {path, first->target, first->target_start_line, first->target_end_line,
                            consumers, sites, usage});
        if (result.size() > 4) result.pop_back();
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
    // Count the original vocabulary, before translation hints expand one word.
    return std::count_if(tokens.begin(), tokens.end(), [](const auto& token) { return !stop_word(token); }) >= 4;
}

bool source_query_workspace_configuration(const std::vector<std::string>& tokens) {
    const auto contains_any = [&](const auto& values) {
        return std::any_of(values.begin(), values.end(), [&](std::string_view term) {
            return std::find(tokens.begin(), tokens.end(), term) != tokens.end();
        });
    };
    constexpr auto workspace = std::to_array<std::string_view>({
        "workspace", "workspaces", "monorepo", "монорепо", "монорепозиторий", "монорепозитория", "монорепозитории"
    });
    constexpr auto configuration = std::to_array<std::string_view>({
        "build", "package", "packages", "manifest", "configuration", "config", "root",
        "пакет", "пакеты", "пакетов", "пакетах", "сборка", "сборки", "сборку", "корень", "корня", "корне"
    });
    constexpr auto tests = std::to_array<std::string_view>({
        "vitest", "jest", "playwright", "pytest", "ctest", "test", "tests", "testing", "тест", "тестов", "тесты"
    });
    return contains_any(workspace) && contains_any(configuration) && !contains_any(tests);
}

std::optional<SourceOperationQuery> source_operation_query(const std::vector<std::string>& tokens) {
    const auto has = [&](std::string_view word) {
        return std::find(tokens.begin(), tokens.end(), word) != tokens.end();
    };
    const auto has_any = [&](const auto& words) { return std::any_of(words.begin(), words.end(), has); };
    constexpr auto edit = std::to_array<std::string_view>({"save", "update", "persist", "сохранить", "сохраняет"});
    constexpr auto approval = std::to_array<std::string_view>({"approve", "approval", "согласование", "согласования"});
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

bool source_query_function_values(const std::vector<std::string>& tokens) {
    static constexpr auto words = std::to_array<std::string_view>({
        "callback", "callbacks", "колбэк", "колбек", "коллбэк", "коллбек", "обработчиком"
    });
    const auto has = [&](std::string_view t) { return std::find(tokens.begin(), tokens.end(), t) != tokens.end(); };
    return std::any_of(words.begin(), words.end(), has) ||
        ((has("passed") || has("pass") || has("передают") || has("передается")) &&
         (has("prop") || has("props") || has("argument") || has("аргумент") || has("обработчик")));
}

bool source_query_incoming_references(const std::vector<std::string>& tokens) {
    const auto has = [&](std::string_view token) {
        return std::find(tokens.begin(), tokens.end(), token) != tokens.end();
    };
    static constexpr auto requests = std::to_array<std::string_view>({
        "caller", "callers", "callsites", "dependents", "usages", "затрагивает", "использования", "рендерится",
        "вызывает", "вызывают", "вызывается", "вызываются", "вызовы", "вызовов",
        "использует", "используют", "используется", "используются", "ссылается", "ссылаются", "затронет"
    });
    return source_query_function_values(tokens) || std::any_of(requests.begin(), requests.end(), has) ||
        (has("call") && (has("site") || has("sites"))) ||
        ((has("who") || has("what") || has("which")) &&
            (has("calls") || has("uses") || has("imports") || has("references") ||
             (!has("does") && !has("do") && (has("call") || has("use") || has("import") || has("reference"))))) ||
        (has("where") && (has("used") || has("called") || has("render") || has("rendered")));
}
}
