#include "source_passage.h"
#include "source_evidence.h"
#include "context_internal.h"
#include "source_query_terms.h"
#include <algorithm>
#include <array>
#include <bit>
#include <re2/re2.h>

namespace shin::context {
namespace {
void checked(bool ok) {
    if (!ok) throw CliError("source-discovery-sql", "source-discovery", "Could not tokenize source passages.",
                            1, false, "Retry the source query.");
}

struct CallableMatch {
    std::string_view name;
    bool statement;
};

// A block opener after a parenthesized name is not sufficient to identify
// a definition. In a control statement the name is still a lexical clue.
std::optional<CallableMatch> next_callable(std::string_view& remaining) {
    if (remaining.find('(') == remaining.npos) return {};
    static const re2::RE2 header(
        R"((?m)/\*(?s:.*?)\*/|^[ \t]*((?:[a-zA-Z_$][\w$:<>,*&?.\[\]]*[ \t]+)*)([a-zA-Z_$][\w$]*(?:::[a-zA-Z_$][\w$]*)*)[ \t]*\([^;{}()]*\)\s*(?:const\s*)?(?:noexcept\s*)?(?:\{|:|=>))");
    static constexpr auto keywords = std::to_array<std::string_view>({
        "if", "elif", "else", "for", "while", "with", "except", "return", "await",
        "yield", "throw", "raise", "switch", "case", "catch", "assert"
    });
    std::string_view prefix, name;
    while (re2::RE2::FindAndConsume(&remaining, header, &prefix, &name)) {
        if (name.empty()) continue; // block comment
        const auto first = prefix.substr(0, prefix.find_first_of(" \t"));
        if (first == "async") {
            const auto at = prefix.find_first_not_of(" \t", first.size());
            if (at != prefix.npos) {
                const auto word = prefix.substr(at, prefix.find_first_of(" \t", at) - at);
                if (word == "with" || word == "for") return CallableMatch{name, true};
            }
        }
        return CallableMatch{name, std::find(keywords.begin(), keywords.end(), first) != keywords.end()};
    }
    return {};
}

bool asks_for_dependency(std::string_view phrase) {
    static const re2::RE2 marker(R"((?i:\b(?:helpers?|delegat\w*|underlying|relies|rely|depend\w*)\b))");
    return re2::RE2::PartialMatch(phrase, marker);
}

} // namespace

// Preserve identifier adjacency in both the question and a qualified name.
std::string SourcePassageQuery::split_case(std::string_view text) {
    std::string result;
    std::size_t start = 0;
    for (std::size_t i = 1; i < text.size(); ++i) {
        if (!is_ascii_upper(text[i])) continue;
        // A plural suffix on an acronym is not another word (IDs, URLs).
        const bool plural = i + 1 < text.size() && is_ascii_upper(text[i-1]) && text[i+1] == 's' &&
            (i + 2 == text.size() || !is_ascii_lower(text[i+2]));
        if (plural || !identifier_word_boundary(text, i)) continue;
        if (!start) result.reserve(text.size() + 1);
        result.append(text.substr(start, i - start));
        result.push_back(' ');
        start = i;
    }
    result.append(text.substr(start));
    return result;
}

SourceTokenizer::SourceTokenizer(sqlite3* db, Mode mode) {
    const bool stem = mode == Mode::porter;
    const char* args[] = {"unicode61"};
    void* context = nullptr;
    Fts5Tokenizer* created = nullptr;
    auto* fts = source_fts_api(db);
    checked(fts->xFindTokenizer_v2(fts, stem ? "porter" : "unicode61", &context, &api) == SQLITE_OK &&
            api->xCreate(context, args, stem ? 1 : 0, &created) == SQLITE_OK);
    instance = {created, api->xDelete};
}

void SourceTokenizer::scan(std::string_view text, void* visitor, Callback callback) const {
    checked(api->xTokenize(instance.get(), visitor, FTS5_TOKENIZE_DOCUMENT, text.data(), static_cast<int>(text.size()),
                           nullptr, 0, callback) == SQLITE_OK);
}

std::vector<SourcePassageQuery::Token> SourcePassageQuery::tokenize(std::string_view text) const {
    std::vector<Token> tokens;
    tokenizer.each(text, [&](std::string_view stem, std::size_t begin, std::size_t end) {
        tokens.push_back({std::string(stem), begin, end});
    });
    return tokens;
}

SourcePassageQuery::SourcePassageQuery(sqlite3* db, std::string_view query, bool descriptive, bool conditional)
    : tokenizer(db, SourceTokenizer::Mode::porter) {
    const auto expanded = split_case(query);
    std::vector<SourceConcepts::Word> vocabulary;
    std::optional<std::size_t> previous;
    std::size_t pair_count = 0;
    bool continuing = false;
    for (const auto& word : tokenize(expanded)) {
        auto spelling = expanded.substr(word.begin, word.end - word.begin);
        for (auto& ch : spelling) ch = ascii_lower(ch);
        if (spelling.size() < 2 || is_query_stop_word(spelling) || spelling == "before" || spelling == "after") {
            previous.reset();
            continue;
        }
        const auto [entry, inserted] = words.try_emplace(word.stem, words.size());
        if (inserted) vocabulary.push_back({word.stem, spelling});
        const auto index = entry->second;
        if (previous && *previous != index) {
            if (!continuing) {
                if (!phrases.empty()) phrases.push_back(phrase_break);
                phrases.push_back(static_cast<std::uint8_t>(*previous));
            }
            phrases.push_back(static_cast<std::uint8_t>(index));
            ++pair_count;
            continuing = true;
        } else continuing = false;
        previous = index;
        if (pair_count >= 64 || words.size() >= phrase_break) return;
    }
    if ((!descriptive && !conditional) || query.find_first_of("/\\_`\"#") != query.npos) return;
    static const re2::RE2 literal(R"('(?:[^'\n]+)'|::|[a-zA-Z0-9]\.[a-zA-Z0-9])");
    if (re2::RE2::PartialMatch(query, literal)) return;
    // Explicit test intent must not be biased toward production paths.
    if (words.contains("test") || words.contains("spec") || words.contains("mock") || words.contains("fixtur")) return;
    // Keep every token for literal matching. In a longer description,
    // grammatical connectors should not take the last concept slots.
    if (descriptive && vocabulary.size() > SourceConcepts::max_groups) {
        std::erase_if(vocabulary, [](const auto& word) {
            return word.spelling == "even" || word.spelling == "if" || word.spelling == "while" ||
                   word.spelling == "its" || word.spelling == "their" || word.spelling == "lets";
        });
    }
    // Normalize the built-in vocabulary with the same Porter implementation
    // as project text. The shared lookup contains no query or source data.
    static const SourceConcepts::Families families = [this] {
        SourceConcepts::Families result;
        for (std::string_view group : {
            "create construct instantiate", "delete remove erase", "modify change edit",
            "initialize initialise init setup", "shutdown stop terminate", "start launch spawn",
            "compute calculate calculation", "check validate verify validation verification",
            "compare comparison match", "select choose pick selection", "search find lookup",
            "combine aggregate aggregation", "sort order", "split separate", "copy duplicate clone",
            "keep kept retain retention", "discard drop ignore", "retry reattempt", "rollback revert undo",
            "parse parser parsing", "compile compiler compilation", "generate generator generation",
            "encode encoder encoding", "decode decoder decoding", "serialize serialise serialization",
            "deserialize deserialise deserialization", "read reader load", "write writer save persist",
            "flush sync fsync", "directory folder dir", "filename basename",
            "suffix extension ext", "temporary temp tmp", "previous prior earlier",
            "limit cap maximum max", "minimum min", "configuration config settings", "option parameter argument",
            "error failure exception", "message notification", "warn warning", "identifier id",
            "repository repo", "database db", "index indexing indexer",
            "queue enqueue", "cancel cancellation", "dispatch dispatcher", "timeout deadline",
            "listen listener", "invoke call invocation", "handle handler",
            "endpoint route", "url uri", "package bundle", "install installer installation",
            "download fetch", "upload submit", "connect connection", "hash digest checksum",
            "render renderer", "view display", "dialog modal", "button btn", "color colour"
        }) {
            std::vector<SourceConcepts::Word> family;
            for (const auto& word : tokenize(group))
                family.push_back({word.stem, std::string(group.substr(word.begin, word.end - word.begin))});
            for (const auto& word : family) result.try_emplace(word.stem, family);
        }
        return result;
    }();
    if (descriptive && !conditional && vocabulary.size() <= SourceConcepts::max_groups) {
        prepare_associations(vocabulary);
        // File routes keep original compound names alongside split words.
        // Recover an adjacent spoken name without scanning graph vertices.
        if (asks_for_dependency(query)) {
            caller_question = to_lower(compact_whitespace(expanded));
            for (std::size_t end = 0; end < vocabulary.size(); ++end) {
                std::string joined;
                for (std::size_t start = end + 1; start > 0 && end + 1 - start < 6; --start) {
                    const auto& term = vocabulary[start-1].spelling;
                    if (term.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") != term.npos ||
                        term.size() + joined.size() > 80) break;
                    joined.insert(0, term);
                    if (end + 2 - start < 3) continue;
                    if (!caller_names.empty()) caller_names += " OR ";
                    caller_names += '"' + joined + '"';
                }
            }
        }
    }
    std::erase_if(vocabulary, [](const auto& word) {
        return word.spelling == "code" || word.spelling == "function" || word.spelling == "based" ||
               word.spelling == "whether" || word.spelling == "between" || word.spelling == "both" ||
               word.spelling == "locate" || word.spelling == "describe" || word.spelling == "explain";
    });
    if (conditional) {
        if (vocabulary.size() < 3 || vocabulary.size() > SourceConcepts::max_groups) return;
        prepare_operations(vocabulary, query);
        // Keep the literal route. A test can help only when it spells out
        // the same constraint, including its direction and word order.
        bool after = false;
        for (const auto& token : tokenize(expanded)) {
            if (after) constraint.push_back(token.stem);
            if (token.stem == "without") after = true;
        }
        return;
    }
    descriptive_question = true;
    if (vocabulary.size() == 2) {
        const auto group = families.find(vocabulary.front().stem);
        if (group != families.end()) {
            leading_family = group->second;
            object_stem = vocabulary.back().stem;
        }
    }
    plan.prepare(vocabulary, families);
    if (plan.active()) {
        prepare_statement(query, vocabulary);
        prepare_operations(vocabulary, query);
        behavior = requested_behavior(query);
    }
}

bool SourcePassageQuery::adjacent_words(std::size_t left, std::size_t right) const {
    const std::array pair{left, right};
    return std::search(phrases.begin(), phrases.end(), pair.begin(), pair.end()) != phrases.end();
}

// A compact endpoint pair may carry no other literal term in the test.
// Require the same unit after both endpoint words in the question, both
// parameters together, and an independent literal in the visible header.
bool SourcePassageQuery::parameter_pair(std::string_view prefix, std::string_view condition) const {
    if (range_start.empty() || prefix.empty()) return false;
    static const re2::RE2 compare(R"(^\s*if\s*\(\s*([a-z]{5,48})\s*[<>]=?\s*([a-z]{5,48})\s*(?:\)|&&|\|\|))");
    std::string_view a, b;
    if (!re2::RE2::PartialMatch(condition, compare, &a, &b)) return false;
    if (a.starts_with(range_end)) std::swap(a, b);
    if (!a.starts_with(range_start) || !b.starts_with(range_end)) return false;
    const auto unit = a.substr(range_start.size());
    if (unit.size() < 3 || unit != b.substr(range_end.size())) return false;
    const auto term = words.lower_bound(unit);
    if (term == words.end() || !term->first.starts_with(unit) ||
        (std::next(term) != words.end() && std::next(term)->first.starts_with(unit))) return false;
    const auto left = words.find(range_start)->second, right = words.find(range_end)->second;
    if (!adjacent_words(left, term->second) || !adjacent_words(right, term->second)) return false;
    auto rest = prefix;
    while (const auto call = next_callable(rest)) {
        if (call->statement) continue;
        const auto signature = prefix.substr(0, prefix.size() - rest.size());
        if (!signature.ends_with('{')) continue;
        const auto args = signature.substr(signature.rfind('('));
        // An identifier in a default value can refer to a global.
        if (args.find('=') != args.npos || !mentions_identifier(args, a) || !mentions_identifier(args, b)) continue;
        const auto other = word_bits(call->name) & ~((std::uint64_t{1} << left) |
            (std::uint64_t{1} << right) | (std::uint64_t{1} << term->second));
        if (!other) continue;
        int depth = 1;
        for (char ch : rest) {
            if (ch == '{') ++depth;
            if (ch == '}' && --depth == 0) return false;
        }
        return depth == 1;
    }
    return false;
}

// A declaration may have an extra verb or qualifier at either end.
// Require the entire remaining phrase in order, with no intervening gaps.
bool SourcePassageQuery::spells_compound(std::string_view name, std::size_t count) const {
    if (count < 2 || count > SourceConcepts::max_groups || phrases.size() < count) return false;
    const auto tokens = tokenize(split_case(name));
    if (tokens.size() != count + 1) return false;
    std::array<std::size_t, SourceConcepts::max_groups + 1> ids{};
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const auto it = words.find(tokens[i].stem);
        ids[i] = it == words.end() ? phrase_break + 1 : it->second;
    }
    for (const auto first : {ids.begin(), ids.begin() + 1}) {
        if (std::search(phrases.begin(), phrases.end(), first, first + count) != phrases.end()) return true;
    }
    return false;
}

bool SourcePassageQuery::spells_caller(std::string_view name) const {
    if (caller_question.empty() || caller_names.empty()) return false;
    auto phrase = to_lower(split_case(name));
    std::replace(phrase.begin(), phrase.end(), '_', ' ');
    const auto spaces = std::count(phrase.begin(), phrase.end(), ' ');
    if (spaces < 2 || spaces > 5 || phrase.find("  ") != phrase.npos) return false;
    // A symbol named PaymentFormHelper is not by itself a request for a
    // dependency. The question must supply a separate relationship word.
    return !asks_for_dependency(phrase) && mentions_identifier(caller_question, phrase);
}

unsigned SourcePassageQuery::constraint_support(std::string_view title) const {
    if (constraint.empty()) return 0;
    std::uint64_t before = 0;
    const auto tokens = tokenize(title);
    for (auto it = tokens.begin(); it != tokens.end(); ++it) {
        if (it->stem == "without") {
            if (!std::equal(std::next(it), tokens.end(), constraint.begin(), constraint.end(),
                            [](const auto& word, const auto& stem) { return word.stem == stem; })) return 0;
            const int subject = std::popcount(before);
            if (subject < 2 || subject + constraint.size() < 4) return 0;
            return static_cast<unsigned>(2 * (subject + constraint.size()));
        }
        if (const auto found = words.find(it->stem); found != words.end())
            before |= std::uint64_t{1} << found->second;
    }
    return 0;
}

SourceConcepts::Support SourcePassageQuery::terms(std::string_view text) const {
    SourceConcepts::Support found;
    tokenizer.each(split_case(text), [&](std::string_view stem, auto, auto) { plan.count(stem, found); });
    return found;
}

bool SourcePassageQuery::multi_operation(std::string_view question) const {
    if (words.size() < 5 || question.find_first_of("/\\_`#\"") != question.npos) return false;
    for (const auto* term : {"test", "spec", "fixtur", "mock", "example", "exampl", "e2e", "document", "import"})
        if (words.contains(term)) return false;
    return question.find(',') != question.npos || mentions_identifier(question, "and");
}

std::uint64_t SourcePassageQuery::word_bits(std::string_view text) const {
    std::uint64_t result = 0;
    tokenizer.each(split_case(text), [&](std::string_view stem, auto, auto) {
        const auto it = words.find(stem);
        if (it != words.end()) result |= std::uint64_t{1} << it->second;
    });
    return result;
}

// A run of records can express the user's phrase as a compound key.
// Require a repeated constructor in code. Prose and isolated messages
// do not identify a table of entries.
std::optional<std::size_t> SourcePassageQuery::entry_key(std::string_view text) const {
    if (text.find("(\"") == text.npos || text.find_first_of("-_") == text.npos) return {};
    static const re2::RE2 record(
        R"rx(\b([A-Z][\w$]*)\s*\("([a-zA-Z][a-zA-Z0-9_-]{1,79})"\s*,)rx");
    const auto code = source_code_only(text);
    std::string_view rest = text, type, key, matched;
    std::map<std::string_view, unsigned> counts;
    std::optional<std::size_t> position;
    while (re2::RE2::FindAndConsume(&rest, record, &type, &key)) {
        const auto start = static_cast<std::size_t>(type.data() - text.data());
        if (code[start] != type.front()) continue;
        ++counts[type];
        if (key.find_first_of("-_") == key.npos) continue;
        std::vector<std::size_t> ids;
        for (const auto& token : tokenize(key)) {
            const auto it = words.find(token.stem);
            if (it == words.end()) { ids.clear(); break; }
            ids.push_back(it->second);
        }
        if (ids.size() < 2 || std::search(phrases.begin(), phrases.end(), ids.begin(), ids.end()) == phrases.end())
            continue;
        if (position) return {};
        matched = type;
        position = start;
    }
    return position && counts[matched] >= 2 ? position : std::nullopt;
}

void PassageAliases::observe(std::string_view text) {
    if (overflow) return;
    // Only simple aliases. Do not infer equivalence from assignments,
    // casts, generic instantiations, similarly named types or nearby words.
    static const re2::RE2 assignment(
        R"((?m)^[ \t]*(?:export[ \t]+)?(?:using|type)[ \t]+([A-Za-z_]\w{2,63})[ \t]*=[ \t]*(?:\w+(?:::|\.))*([A-Za-z_]\w{2,63})[ \t]*(?:;|$))");
    static const re2::RE2 imported(
        R"((?m)^[ \t]*(?:from[ \t]+[\w.]+[ \t]+)?import[ \t]+(?:\{[ \t]*)?([A-Za-z_]\w{2,63})[ \t]+as[ \t]+([A-Za-z_]\w{2,63})[ \t]*(?:\}|;|$))");
    const auto code = source_code_only(text);
    const auto collect = [&](const re2::RE2& pattern, bool reversed) {
        re2::StringPiece rest(code), left, right;
        while (!overflow && re2::RE2::FindAndConsume(&rest, pattern, &left, &right)) {
            if (reversed) std::swap(left, right);
            const auto [it, inserted] = bindings.try_emplace(std::string(left), right);
            if (!inserted && it->second != right) it->second.clear();
            if (bindings.size() > 8) { overflow = true; bindings.clear(); }
        }
    };
    collect(assignment, false);
    collect(imported, true);
}

std::uint32_t SourcePassageQuery::alias_groups(const PassageAliases& aliases, std::string_view code,
                                              SourceConcepts::Support original) const {
    std::uint32_t groups = 0;
    for (const auto& [alias, target] : aliases.bindings) {
        if (target.empty() || alias == target || aliases.bindings.contains(target)) continue;
        const auto include = [&](const std::string& name, const std::string& other) {
            if (!mentions_identifier(code, name)) return;
            SourceConcepts::Support match;
            for (const auto& token : tokenize(split_case(other))) {
                if (!words.contains(token.stem)) return;
                plan.count(token.stem, match);
            }
            // One observed name may contribute only one indirect vote,
            // regardless of the length or frequency of its expansion.
            if (match.exact && !(original.groups & match.exact))
                groups |= match.exact & (0U - match.exact);
        };
        include(alias, target);
        include(target, alias);
    }
    return groups;
}

namespace {
// A destructured argument, a default object or a type annotation can hide
// a JavaScript/TypeScript header from the ordinary function pattern. Only
// consider an explicit function or a binding with its own arrow. Matching
// stays inside the existing fragment, with no cross-file syntax guesses.
void script_headers(std::string_view code, const auto& visit) {
    static const re2::RE2 start(
        R"((?m)^[ \t]*(?:export[ \t]+)?(?:(?:default[ \t]+)?(?:async[ \t]+)?function[ \t]+([a-zA-Z_$][\w$]*)|(?:const|let|var)[ \t]+([a-zA-Z_$][\w$]*)\s*=\s*(?:async\s+)?))");
    static const re2::RE2 parameters(
        R"(\s*(?:<[^<>{};()]*>\s*)?\((?:[^;(){}]|\{[^(){}]*\})*\)\s*(?::\s*[a-zA-Z_$][\w$.,<>|\[\]& \t]*)?\s*(=>|\{))");
    re2::StringPiece rest(code), function, variable, opener;
    while (re2::RE2::FindAndConsume(&rest, start, &function, &variable)) {
        auto tail = rest;
        if (!re2::RE2::Consume(&tail, parameters, &opener)) continue;
        if (function.empty() ? opener != "=>" : opener != "{") continue;
        visit(function.empty() ? variable : function);
    }
}

std::optional<std::size_t> definition(std::string_view code, std::string_view name) {
    // A declaration must use the exact spelling. Ignore ordinary calls,
    // prototypes and declarations quoted in comments.
    static const re2::RE2 binding(
        R"((?m)^[ \t]*(?:(?:export|default|public|private|final|abstract|sealed|internal|static)\s+)*(?:(?:class|struct|enum)\s+([A-Za-z_$][\w$]*)[^;{}\n]*\s*\{|(?:const|let|var)\s+([a-zA-Z_$][\w$]*)\s*=\s*(?:async\s+)?\([^;{}()]*\)\s*=>))");
    re2::StringPiece rest(code), declared, variable;
    while (const auto match = next_callable(rest)) {
        if (match->statement) continue;
        declared = match->name;
        if (declared.substr(declared.rfind(':') + 1) != name) continue;
        const auto line = code.rfind('\n', static_cast<std::size_t>(declared.data() - code.data()));
        return line == code.npos ? 0 : line + 1;
    }
    rest = code;
    while (re2::RE2::FindAndConsume(&rest, binding, &declared, &variable)) {
        const auto symbol = declared.empty() ? variable : declared;
        if (symbol != name) continue;
        const auto line = code.rfind('\n', static_cast<std::size_t>(symbol.data() - code.data()));
        return line == code.npos ? 0 : line + 1;
    }
    std::optional<std::size_t> header;
    script_headers(code, [&](std::string_view symbol) {
        if (header || symbol != name) return;
        const auto line = code.rfind('\n', static_cast<std::size_t>(symbol.data() - code.data()));
        header = line == code.npos ? 0 : line + 1;
    });
    // Typed destructuring can itself contain a callback type, braces
    // and semicolons. Require the exact declared name, balanced parameters
    // and a body opener. A signature alone cannot confirm an implementation.
    if (header || code.find("function") == code.npos) return header;
    static const re2::RE2 typed(
        R"((?m)^[ \t]*(?:(?:export|default|async)\s+)*function\s+([A-Za-z_$][\w$]*)\s*(?:<[^<>{};()]*>\s*)?\()");
    static const re2::RE2 body(
        R"(\s*(?::\s*(?:[a-zA-Z_$][\w$.,<>|\[\]& \t]*|\{[^{}]*\}))?\s*\{)");
    rest = code;
    while (re2::RE2::FindAndConsume(&rest, typed, &declared)) {
        if (declared != name) continue;
        int level = 1;
        std::size_t i = 0;
        while (i < rest.size() && level) {
            if (rest[i] == '(') ++level;
            if (rest[i] == ')') --level;
            ++i;
        }
        auto tail = rest.substr(i);
        if (level || !re2::RE2::Consume(&tail, body)) continue;
        const auto line = code.rfind('\n', static_cast<std::size_t>(declared.data() - code.data()));
        return line == code.npos ? 0 : line + 1;
    }
    return header;
}
}

SourcePassageMatch SourcePassageQuery::reference(
        std::string_view text, std::string_view name, unsigned support, bool documented, std::string_view setup) const {
    const auto code = source_code_only(text);
    auto header = definition(code, name);
    if (header && !setup.empty()) {
        const auto producer = definition(code, setup);
        if (producer && *producer < *header && *header - *producer <= 640) header = producer;
    }
    if (!header && !documented) return {};
    const auto remaining = terms(code).exact & ~terms(name).groups;
    if (!header) {
        const auto at = text.find('"' + std::string(name) + '"');
        if (at == text.npos || at == 0 || !remaining) return {};
        const auto prefix = text.substr(0, at);
        const auto prev = prefix.find_last_not_of(" \t");
        if (prev == text.npos || std::string_view("[(,{=:").find(prefix[prev]) == text.npos ||
            code[prev] != prefix[prev]) return {};
    }
    if (!remaining && support < 6) return {};
    return {support + static_cast<unsigned>(std::popcount(remaining)) + (header ? 4U : 0U), header};
}

SourcePassageQuery::Evidence SourcePassageQuery::support(
        std::string_view text, std::string_view path, const SourceConcepts::Ranking& ranking,
        const PassageAliases* aliases, bool require_name) const {
    using Support = SourceConcepts::Support;
    // Corroboration is capped per field. Repeated calls or more aliases in
    // the same statement do not accumulate extra votes.
    int named = 0;
    std::optional<std::size_t> header;
    // Offsets must refer to the original source projection, before splitting
    // identifiers or skipping string literals.
    const auto masked = source_code_only(text);
    const auto score_names = [&] {
        auto rest = std::string_view(masked);
        while (const auto match = next_callable(rest)) {
            const auto candidate = terms(match->name);
            if (!candidate.anchored()) continue;
            const int score = ranking.score(candidate);
            if (score <= named) continue;
            named = score;
            if (match->statement) { header.reset(); continue; }
            const auto line = text.rfind('\n', static_cast<std::size_t>(match->name.data() - masked.data()));
            header = line == text.npos ? 0 : line + 1;
        }
    };
    // A required name can reject a fragment early. Otherwise defer the
    // declaration scan until the masked code independently qualifies.
    if (require_name) score_names();
    // An observed name can keep a statement in the lexical results. Only
    // a declaration can move the window to the beginning of a header.
    if (require_name && !named && !aliases) return {};
    // A path or an adjacent posting may help a fragment reach the shortlist.
    // It cannot substitute for an original query stem in the masked code.
    // When removing prose left the bytes unchanged, a single tokenizer pass
    // supplies both fields. Keep their separate weights and eligibility.
    const bool identical = masked == text;
    Support body;
    if (!identical) {
        body = terms(text);
        if (!body.exact || (!body.anchored() && !aliases)) return {};
    }
    const auto identifiers = split_case(masked);
    Support code, statement;
    int close = 0;
    std::size_t last = 0;
    tokenizer.each(identifiers, [&](std::string_view stem, std::size_t begin, std::size_t end) {
        if (statement.groups && std::string_view(identifiers).substr(last, begin - last).find_first_of(";{}\n") != text.npos)
            statement = {};
        last = end;
        const auto prior = statement;
        plan.count(stem, statement);
        if (prior.groups == statement.groups && prior.exact == statement.exact) return;
        code.groups |= statement.groups;
        code.exact |= statement.exact;
        if (statement.anchored()) close = std::max(close, ranking.score(statement));
    });
    if (!code.exact) return {};
    if (identical) body = code;
    const auto indirect = aliases ? alias_groups(*aliases, masked, code) : 0U;
    if (require_name && !named && !indirect) return {};
    body.groups |= indirect;
    code.groups |= indirect;
    if (!code.anchored()) return {};

    if (!require_name) score_names();
    const auto owner = terms(path.substr(path.rfind('/') + 1));
    return {ranking.score(body) + ranking.score(code) + ranking.score(owner) + 2 * named + close, header};
}

SourcePassageQuery::Detail SourcePassageQuery::detail(
        std::string_view text, std::string_view neighbor, SourceConcepts::Support shown) const {
    // Find a cluster of terms missing from the leading excerpt. Only the
    // first half of a window competes, leaving space for the operation itself.
    using Support = SourceConcepts::Support;
    struct Line { std::size_t begin, end; Support body, code; };
    if (!(terms(text).groups & ~shown.groups)) return {};
    std::string joined(text);
    joined.append(neighbor);
    const auto masked = source_code_only(joined);
    std::vector<Line> lines;
    Support central;
    for (std::size_t pos = 0; pos < joined.size();) {
        const auto end = joined.find('\n', pos);
        const auto stop = end == joined.npos ? joined.size() : end + 1;
        const auto line = std::string_view(joined).substr(pos, stop - pos);
        const auto body = terms(line);
        if (body.groups) {
            const auto identifiers = std::string_view(masked).substr(pos, stop - pos);
            const auto code = line == identifiers ? body : terms(identifiers);
            if (pos < text.size()) central.groups |= code.groups;
            lines.push_back({pos, stop, body, code});
        }
        pos = stop;
    }
    Detail best;
    if (!(central.groups & ~shown.groups)) return best;
    for (auto first = lines.begin(); first != lines.end() && first->begin < text.size(); ++first) {
        Support body, code;
        for (auto line = first; line != lines.end() && line->end - first->begin <= 512; ++line) {
            body.groups |= line->body.groups;
            code.groups |= line->code.groups;
            code.exact |= line->code.exact;
        }
        if (!code.anchored()) continue;
        const auto fresh = body.groups & ~shown.groups;
        if (!(fresh & code.groups)) continue;
        const int score = 2 * std::popcount(fresh) + 2 * std::popcount(fresh & code.groups) +
                          std::popcount(fresh & code.exact) + std::popcount(code.exact) +
                          2 * std::popcount(central.groups);
        if (score >= best.strength) best = {score, first->begin};
    }
    // Include a short lead-in for a matching guard or assignment before
    // the cluster. The chosen offset always starts on a line boundary.
    if (best.strength && best.offset) {
        for (const auto& line : lines) {
            if (line.begin >= best.offset) break;
            if (best.offset - line.begin <= 256 && (line.body.groups & ~shown.groups)) {
                best.offset = line.begin;
                break;
            }
        }
    }
    return best;
}

SourcePassageMatch SourcePassageQuery::match(std::string_view text) const {
    // Both identifier and diagnostic evidence require an adjacent pair.
    if (phrases.empty()) return {};
    // A compound name by a block opener can help locate the code. A
    // control statement keeps its lexical window and supplies no header.
    SourcePassageMatch best;
    // Count independent words, not repeated spellings of a stem. A name may
    // reverse an adjacent pair ("record saved" -> saveRecord). Prose may not.
    const auto evidence = [&](std::string_view part, bool identifier) {
        std::size_t previous = words.size(), end = 0;
        std::uint64_t seen = 0;
        bool adjacent = false;
        std::size_t count = 0;
        tokenizer.each(part, [&](std::string_view stem, std::size_t begin, std::size_t finish) {
            ++count;
            const auto hit = words.find(stem);
            if (hit == words.end()) { previous = words.size(); return; }
            const auto index = hit->second;
            seen |= std::uint64_t{1} << index;
            if (previous != words.size() && (identifier || part.substr(end, begin - end).find_first_not_of(" \t") == part.npos)) {
                if (adjacent_words(previous, index) || (identifier && adjacent_words(index, previous))) adjacent = true;
            }
            previous = index;
            end = finish;
        });
        return std::pair{adjacent ? seen : std::uint64_t{}, count};
    };
    const auto consider = [&](std::string_view name, std::string_view source, bool supplemental, bool statement) {
        if (name.empty()) return;
        const auto [seen, size] = evidence(split_case(name), true);
        const auto count = static_cast<unsigned>(std::popcount(seen));
        if (count < 2 || count * 2 < size) return;
        // A short binding may name the object but omit the requested action.
        // Require independent coverage and keep the ordinary header ahead
        // on equal word support unless the binding covers the whole query.
        if (supplemental && count * 3 < plan.size()) return;
        const bool partial = supplemental && count < plan.size();
        const auto strength = 2 * count + (count == size ? 1U : 0U) - (partial ? 2U : 0U);
        if (strength <= best.strength) return;
        const auto line = text.rfind('\n', static_cast<std::size_t>(name.data() - source.data()));
        best = {strength, line == text.npos ? 0 : line + 1, count};
        if (statement) best.header.reset();
    };
    const bool script = text.find("=>") != text.npos ||
                        (text.find("function") != text.npos && text.find('{') != text.npos);
    std::string masked;
    if (script || text.find('`') != text.npos) masked = source_code_only(text);
    const std::string_view code_text = masked.empty() ? text : std::string_view(masked);
    auto rest = code_text;
    while (const auto match = next_callable(rest)) consider(match->name, code_text, false, match->statement);
    if (script) script_headers(code_text, [&](std::string_view symbol) { consider(symbol, code_text, true, false); });
    if (best.strength || words.size() < 3 || text.find('"') == text.npos) return best;
    // A diagnostic may explain the surrounding check. Require a word in
    // common with the code, otherwise UI strings alone would outrank it.
    static const re2::RE2 literal(R"rx(//[^\n]*|/\*(?s:.*?)\*/|"[^"\n]*")rx");
    rest = re2::StringPiece(text.data(), text.size());
    re2::StringPiece part;
    std::uint64_t diagnostic = 0;
    // Consume comments as a whole, including any quotes they contain.
    // Only a quoted match contributes its interior to the length budget.
    while (literal.Match(rest, 0, rest.size(), re2::RE2::UNANCHORED, &part, 1)) {
        rest = text.substr(static_cast<std::size_t>(part.data() - text.data()) + part.size());
        if (part.front() != '"') continue;
        const auto value = part.substr(1, part.size() - 2);
        if (value.size() < 7 || value.size() > 192) continue;
        const auto seen = evidence(value, false).first;
        if (std::popcount(seen) >= 3) diagnostic |= seen;
    }
    if (!diagnostic) return best;
    std::string code(text);
    re2::RE2::GlobalReplace(&code, literal, " ");
    for (const auto& word : tokenize(split_case(code))) {
        const auto hit = words.find(word.stem);
        if (hit != words.end() && (diagnostic & (std::uint64_t{1} << hit->second))) return {1, std::nullopt};
    }
    return best;
}
}
