#include "source_passage.h"
#include "source_evidence.h"

#include <algorithm>
#include <bit>
#include <re2/re2.h>
#include <re2/set.h>
#include <stdexcept>

namespace shin::context {
// Natural questions often describe an operation without spelling the API.
// Require evidence for two independent facets before considering a probe.
// The dictionary contains portable vocabulary, never project symbols or paths.
// An operation probe is only a locator. Verify it in masked code afterwards.
namespace {
enum class Owner { observed, named };
enum class Access { none, filter, assign, read };
enum class Proof { use, compare_members, compare_keys, fallback, rejection, prefix, translation };

struct Constraints {
    std::string_view companion{};
    std::string_view terms{};
    Proof proof = Proof::use;
    Owner owner = Owner::observed;
    bool contextual = false;
    Access access = Access::none;
};
struct Operation {
    std::string_view subject, qualifier, anchors, evidence;
    // A usage pattern requires an executable witness inside one declaration.
    std::string_view usage{};
    // These phrases are interpreted only as a unit, outside lexical ranking.
    std::string_view phrasing{};
    // Additional facets restrict both the locator and the displayed code.
    Constraints constraints{};
};

// Both anchor and evidence columns must match. Keep discriminating spellings
// here rather than broadening the main BM25 expression with common verbs.
constexpr Operation operations[] = {
    {"directory folder path filesystem", "symlink symbolic shortcut",
     "nofollow symlink reparse readlink", "open openat directory path status attributes"},
    {"parallel concurrent threads synchronization race", "one once single shared duplicate copies lazy initialization",
     "once singleton oncelock lazylock", "call init initialize lazy dispatch sync shared"},
    {"connection relationship dependency edge edges graph", "incoming outgoing source destination reverse direction ends",
     "incoming outgoing adjacency successors predecessors", "edge graph link source target node"},
    {"multibyte unicode encoding character codepoint", "split segment chunk truncate cut part length boundary",
     "utf8 utf16 unicode codepoint surrogate", "line offset segment byte boundary length size"},
    {"identifier name variable symbol", "camel snake kebab compound joined spelling",
     "underscore compound camelcase pascalcase snakecase", "word identifier token split boundary"},
    {"memory disk storage allocation bytes", "limit bound quota cap ceiling exceed maximum",
     "budget quota capacity maximum", "byte bytes size limit capacity"},
    {"thread parallel concurrent race simultaneous", "protect prevent exclude wait access writer reader",
     "mutex semaphore synchronized rwlock spinlock", "lock guard acquire release wait"},
    {"retry retries reconnect repeat attempt", "delay sleep schedule longer interval exponential",
     "backoff jitter exponential", "delay attempt retry sleep timeout"},
    {"transaction database sql", "rollback failure atomic undo commit",
     "rollback savepoint transaction", "commit begin abort execute"},
    // The Porter stem of "terminal" also matches "terminate". Require
    // the verb or its action noun before looking for process teardown.
    {"process subprocess child command", "exit timeout cancel stop",
     "waitpid terminateprocess sigterm sigkill waitforsingleobject", "pid process timeout wait exit",
     {}, R"(\bterminat(?:e[ds]?|ing|ion)\b)"},
    {"message queue work job task", "priority fair order oldest schedule",
     "deque priority fifo enqueue", "pop push front queue worker"},
    {"allocation memory buffer array", "grow expansion resize increase capacity",
     "reserve realloc resize capacity", "size length count bytes"},
    {"checksum digest hash fingerprint integrity", "validate check compare detect mismatch changed",
     "sha256 fnv1a64 checksum digest fingerprint", "compare mismatch verify expected actual hash"},
    {"cache cached memoize memoization", "evict expiry expire invalidate oldest discard remove",
     "evict expiry expiration invalidate lru", "erase clear remove delete cache"},
    {"list collection records results", "page pages paging continuation pagination",
     "cursor offset pagination continuation", "limit count remaining next total"},
    {"filename path folder directory", "relative absolute canonical normalize parent",
     "canonical absolute relative normalize", "parent directory file path root"},
    {"text string message field", "quote escape backslash newline special",
     "escape escaping quoted backslash", "append output string write character"},
    {"register subscribe listener event", "notify publish change receive handler",
     "subscribe unsubscribe listener observer callback", "notify event dispatch handler emit"},
    {"configuration option setting preference", "environment fallback override default",
     "getenv environ fallback default", "value config option default environment"},
    {"argument cli flag command", "parse parser unknown required missing invalid",
     "argv argc getopt positional", "argument invalid option flag parse"},
    {"stream pipe stdin socket", "batch block chunk buffer incremental progressively partial",
     "istream stdin streamreader readinto readexactly fread gcount recv", "read buffer input count length size bytes",
     R"(\b(?:read|readinto|readexactly|fread|recv|gcount)\s*\()",
     R"(\b(?:at a time|in stages|in pieces|piece by piece|bit by bit|on the fly)\b)"},
    {"unicode utf8 multibyte codepoint character encoding", "broken corrupt malformed invalid replacement truncated",
     "utf8 utf8proc codepoint textdecoder decode rune surrogate", "iterate decode byte bytes length invalid replace error",
     R"(\b(?:utf8proc_iterate|u8_next|decoderune\w*|decode\w*|codepointat|from_utf8)\s*\()"},
    {"directory folder path filesystem", "outside escape traverse containment confined",
     "relative canonical normalize realpath nofollow isabsolute", "root directory path open file parent",
     R"(\b\w*(?:relative|canonical|realpath|normalize|isabsolute)\w*\s*\()"},
    {"command executable shell subprocess argument", "construct compose assemble build generate invocation run execute",
     "argv execvp processbuilder startinfo", "argument args command executable option action",
     R"(\b(?:argv\s*(?:=[^=]|(?:\.|->)(?:add|insert|append|push_back|emplace_back)\s*\()|execvp\s*\(|processbuilder\s*\(|startinfo\.))", R"(\b(?:run|runs|running|launch|invoke)\b)"},
    {"parser syntax token punctuation", "child element immediate direct contains",
     "child children token childcount firstchild", "node type token kind count index",
     R"(\b\w*(?:child|children|childat|firstchild)\s*(?:\(|\[))"},
    {"module library package import", "extension suffix relative sibling directory",
     "extension extname suffix", "resolve path import module directory file",
     R"(\b(?:extension|extname|suffix)\s*[.(])"},
    {"syntax node tree template scope", "parent ancestor nested enclosing outer",
     "parent ancestor enclosing", "node tree",
     R"(\b\w*parent(?:node)?\s*\()", {},
     {.companion = R"(\b(?:for|while|foreach)\s*\()", .terms = "scope context template", .contextual = true}},
    {"compare equivalent consistent identical change unchanged differ different equality", "parallel concurrent simultaneous",
     "parallel concurrent async", "serial sequential synchronous baseline",
     R"(\b(\w+)\.(\w+)\s*==+\s*(\w+)\.(\w+))", R"(\b(?:at (?:the )?same time|in parallel|side by side)\b)",
     {.proof = Proof::compare_members}},
    {"field setting property configuration workspace environment parameter", "missing absent change different difference compare",
     "expected original baseline previous", "actual observed current",
     R"(\b(\w+)\.(?:contains|has|containskey)\s*\(\s*(\w+(?:\.\w+\(\))?)\s*\)\s*(?:&&|\|\|)\s*(\w+)\.(?:at|get)\s*\(\s*(\w+(?:\.\w+\(\))?)\s*\)\s*[!=]==?)", {},
     {.terms = "contains containskey has", .proof = Proof::compare_keys, .contextual = true}},
    {"option argument flag parameter input", "duplicate twice multiple repeated second",
     "seen", "args argv",
     R"(\b\w*seen\b)", R"(\b(?:two (?:different |separate )?|more than one )(?:inputs?|arguments?|options?|flags?|parameters?)\b)",
     {.proof = Proof::rejection, .contextual = true}},
    {"format file index schema protocol version", "old older obsolete incompatible outdated unsupported rebuild",
     "version revision", "supported compatible generator schema format protocol",
     R"(\b\w*(?:version|revision)\w*\s*(?:[!=]=|[<>]))", {}, {.proof = Proof::rejection}},
    {"array collection list item element fact entry proof", "limit maximum cap oversized excessive",
     "array list collection", "length size count",
     R"(\b(?:size|length|count)\s*(?:\(\s*\))?\s*>=?)", R"(\b(?:too many|at most|no more than)\b)",
     {.terms = "fail invalid reject", .proof = Proof::rejection, .contextual = true}},
    {"file filename path extension", "archive compressed binary opaque exclude",
     "sensitive private secret", "file filename extension suffix",
     R"(\b\w*(?:sensitive|private|secret)\w*\s*\()", {},
     {.companion = R"(\b(?:contains|count|find|includes|has)\s*\()", .terms = "binary opaque archive"}},
    {"document passage page section text body", "heading title metadata",
     "field attribute", "body text content",
     R"(\bcontinue\b)", {},
     {.companion = R"(\b\w*(?:match|contains|search)\w*\s*\()", .terms = "skip exclude ignore non",
      .access = Access::filter}},
    {"coverage question query search", "track coverage initialize",
     "coverage tracking", "term group part token",
     R"(\b(?:resize|reserve|assign|allocate)\s*\()", {},
     {.companion = R"(\b(?:for|while|foreach)\s*\()", .terms = "initialize init make create reserve"}},
    {"document documentation text prose", "source code",
     "document documentation", "source code",
     R"(\b(\w+)\.(?:find|lookup|get)\s*\(\s*(\w+)\s*\))", {},
     {.terms = "find lookup", .proof = Proof::fallback}},
    {"path import dependency module script", "root absolute slash",
     "front startswith starts prefix", "empty length size",
     R"((?:\bfront\s*\(\s*\)|\[\s*0\s*\])\s*[!=]==?\s*\x03|\b(?:starts_?with|hasprefix)\s*\(\s*\x03)",
     {}, {.proof = Proof::prefix, .contextual = true}},
    {"record row line", "decode deserialize restore serialized stored parse",
     "decode deserialize parse", "row record line",
     R"(\b\w+\.\w+\s*=\s*\w+\s*\()", {},
     {.companion = R"(\b(?:object|reader|document|record)\b)", .terms = "section document object reader",
      .owner = Owner::named, .access = Access::assign}},
    {"file path document", "hash checksum digest fingerprint size length timestamp",
     "find lookup", "path file document",
     R"(\b(?:find|lookup)\s*\()", {},
     {.terms = "state metadata properties info entry", .contextual = true, .access = Access::read}},
    {"kind category type class", "priority order rank sort precedence",
     "priority order rank ordinal", "type kind category",
     R"(\breturn\s+(?:static_cast\s*<\s*\w+\s*>|int|ordinal|index)\s*\(\s*\w+\s*\))", {},
     {.terms = "cast ordinal int", .owner = Owner::named}},
    {"filesystem file disk system os", "error exception diagnostic diagnosis",
     "catch except", "system filesystem",
     R"(\bcatch\s*\([^)]*\b\w*error\b\s*&?\s*(\w+)\s*\)\s*\{\s*throw\w*[^;{}]*\b(\w+)\.\s*(?:code|what|message)\s*\()", {},
     {.terms = "code message", .proof = Proof::translation, .contextual = true}}
};

// Interpret phrases as a single cue for a missing subject or qualifier.
// These words never enter the literal query, the graph or the code proof.
// One cue cannot supply both facets, and an explicit operation wins.
struct Cue { std::string_view meaning, phrase; };
constexpr Cue cues[] = {
    {"parallel", R"((?:several|multiple|many|more|two|[2-9]\d*)\s+(?:worker|thread|processor|core)s|(?:all\s+)?at once|simultaneously)"},
    {"compare", R"(same (?:answer|output|result|response)s?|(?:rather|instead) of (?:a )?(?:single|one))"},
    {"limit", R"((?:upper|hard|soft) bound|draw(?:s|ing)? the line|how (?:many|much).{1,45}(?:allow|accept|permit)\w*)"},
    {"exclude", R"(off[- ]limits|(?:always|automatically|permanently) (?:omit|skip|ignore|exclude|filter|block)\w*|(?:excluded|ignored|skipped) by default)"},
    {"track", R"((?:still|yet to) (?:need|cover|match|satisfy)\w*|(?:remaining|unanswered|unmatched|uncovered) (?:parts?|pieces?|terms?|requirements?))"},
    {"format", R"((?:data|artifacts?|output|files?) (?:was |were |is |are )?(?:written|created|produced|saved|generated) (?:by|with|using))"},
    {"workspace", R"((?:continue|resume|restart|pick up) (?:my |our |the )?(?:work|working|session|progress))"},
    {"field", R"((?:settings|options|parameters|values) (?:in effect|actually used)|(?:we|i|you) (?:asked|requested) for)"},
    {"scope", R"((?:inside|within|outside) (?:an? |another |the )?(?:block|loop|scope|function|namespace)s?)"},
    {"heading", R"((?:above|before|outside) (?:an? |the )?(?:main )?(?:body|content|text))"},
    {"absolute", R"((?:top|root) of (?:a |the )?(?:drive|disk|file ?system)|rooted at)"},
    {"directory", R"(working (?:tree|copy)|workspace|project root)"},
    {"stdin", R"(standard input)"}
};

std::vector<int> question_cues(std::string_view question) {
    static const auto patterns = [] {
        re2::RE2::Options options;
        options.set_case_sensitive(false);
        re2::RE2::Set result(options, re2::RE2::UNANCHORED);
        for (const auto& cue : cues)
            if (result.Add("\\b(?:" + std::string(cue.phrase) + ")\\b", nullptr) < 0)
                throw std::logic_error("Invalid question cue.");
        if (!result.Compile()) throw std::logic_error("Invalid question cue set.");
        return result;
    }();
    std::vector<int> matched;
    patterns.Match(question, &matched);
    return matched;
}

// These labels describe requested data, not the operation. A field in
// another object, a comment or a string key is not a visible assignment.
unsigned property_mask(std::string_view name) {
    static const re2::RE2 title(R"((?i:\b(?:title|heading)s?\b))");
    static const re2::RE2 content(R"((?i:\b(?:text|body|content)\b))");
    static const re2::RE2 digest(R"((?i:\b(?:hash|checksum|digest|fingerprint)\b))");
    static const re2::RE2 size(R"((?i:\b(?:size|length|bytes)\b))");
    static const re2::RE2 timestamp(R"((?i:\b(?:timestamp|mtime)\b))");
    unsigned result = 0, bit = 1;
    for (const auto* pattern : {&title, &content, &digest, &size, &timestamp}) {
        if (re2::RE2::PartialMatch(name, *pattern)) result |= bit;
        bit <<= 1;
    }
    return result;
}

unsigned requested_properties(std::string_view question) {
    static const re2::RE2 extraction(
        R"((?i:\b(?:get|read|take[sn]?|extract\w*|obtain\w*|took|comes?|retriev\w*|fetch\w*)\b[^?!]{0,100}\b(from|out of)\b))");
    re2::StringPiece from;
    if (!re2::RE2::PartialMatch(question, extraction, &from)) return 0;
    return property_mask(question.substr(0, static_cast<std::size_t>(from.data() - question.data())));
}

template<class Visitor>
void each_word(std::string_view group, Visitor visit) {
    while (!group.empty()) {
        const auto end = group.find(' ');
        visit(group.substr(0, end));
        if (end == group.npos) break;
        group.remove_prefix(end + 1);
    }
}
} // namespace

struct SourcePassageQuery::OperationWords {
    std::vector<std::string> subject, qualifier;
    std::set<std::string, std::less<>> anchors, evidence, qualifiers;
    std::string expression;
    std::unique_ptr<re2::RE2> usage, phrase, companion;
    Constraints constraints;
};

void SourcePassageQuery::prepare_operations(const std::vector<SourceConcepts::Word>& vocabulary,
                                            std::string_view question) {
    // Only the built-in glossary is shared. Both sides use the index tokenizer.
    static const auto patterns = [this] {
        const auto clause = [](std::string_view names) {
            std::string group;
            each_word(names, [&](std::string_view name) {
                if (!group.empty()) group += " OR ";
                group += '"';
                group += name;
                group += '"';
            });
            return "(" + group + ")";
        };
        std::vector<OperationWords> result;
        for (const auto& op : operations) {
            auto& key = result.emplace_back();
            const auto compile = [](std::string_view pattern) -> std::unique_ptr<re2::RE2> {
                if (pattern.empty()) return {};
                auto compiled = std::make_unique<re2::RE2>("(?i:" + std::string(pattern) + ")");
                if (!compiled->ok()) throw std::logic_error("Invalid source operation pattern.");
                return compiled;
            };
            key.usage = compile(op.usage);
            key.phrase = compile(op.phrasing);
            key.companion = compile(op.constraints.companion);
            key.constraints = op.constraints;
            for (auto& word : tokenize(op.subject)) key.subject.push_back(std::move(word.stem));
            for (auto& word : tokenize(op.qualifier)) key.qualifier.push_back(std::move(word.stem));
            for (auto& word : tokenize(op.anchors)) key.anchors.insert(std::move(word.stem));
            for (auto& word : tokenize(op.evidence)) key.evidence.insert(std::move(word.stem));
            key.expression = clause(op.anchors) + " AND " + clause(op.evidence);
            if (!op.constraints.terms.empty()) {
                for (auto& word : tokenize(op.constraints.terms)) key.qualifiers.insert(std::move(word.stem));
                key.expression += " AND " + clause(op.constraints.terms);
            }
        }
        return result;
    }();
    const auto matches = [&](const auto& stems) {
        return std::any_of(stems.begin(), stems.end(), [&](const auto& term) { return words.contains(term); });
    };
    const auto permitted = [&](const OperationWords& op, bool rooted) {
        if (op.constraints.proof == Proof::fallback) {
            static const re2::RE2 lookup(R"((?i:\b(?:find\w*|search\w*|locat\w*|look\s*up|retriev\w*)\b))");
            if (!re2::RE2::PartialMatch(question, lookup)) return false;
        }
        if (op.constraints.proof == Proof::prefix && !guard_question && !rooted) {
            static const re2::RE2 absolute(R"((?i:\b(?:absolute|slash(?:es)?|rooted)\b))");
            if (!re2::RE2::PartialMatch(question, absolute)) return false;
        }
        return true;
    };
    const auto requested = plan.active() ? requested_properties(question) : 0;
    for (const auto& op : patterns) {
        if (!matches(op.subject) || (op.usage && !plan.active()) || !permitted(op, false)) continue;
        if (op.constraints.access == Access::read && !requested) continue;
        if (requested && op.constraints.access == Access::filter) continue;
        const bool extracting = requested && (op.constraints.access == Access::read ||
                                               op.constraints.access == Access::assign);
        const auto distinct = [&](const std::string& qualifier) {
            return words.contains(qualifier) && std::any_of(op.subject.begin(), op.subject.end(),
                [&](const auto& term) { return term != qualifier && words.contains(term); });
        };
        if (!(extracting && op.constraints.access == Access::assign) &&
            !std::any_of(op.qualifier.begin(), op.qualifier.end(), distinct) &&
            (!op.phrase || !re2::RE2::PartialMatch(question, *op.phrase))) continue;
        // An explicit mechanism (e.g. symlinks) takes precedence over
        // a more general description (e.g. escaping the project root).
        if (operation && !operation->usage && op.usage) continue;
        if (operation) { operation = nullptr; properties = 0; return; }
        operation = &op;
        if (extracting) properties = requested;
    }
    if (!operation && plan.active()) {
        static const auto meanings = [this] {
            std::vector<std::string> result;
            for (const auto& cue : cues) result.push_back(tokenize(cue.meaning).front().stem);
            return result;
        }();
        for (const auto index : question_cues(question)) {
            const auto& term = meanings[index];
            const auto contains = [&](const auto& group) {
                return std::find(group.begin(), group.end(), term) != group.end();
            };
            for (const auto& op : patterns) {
                if (!op.usage || op.constraints.access == Access::read || op.constraints.access == Access::assign ||
                    (requested && op.constraints.access == Access::filter) ||
                    !((contains(op.subject) && matches(op.qualifier)) ||
                                   (contains(op.qualifier) && matches(op.subject)))) continue;
                if (!permitted(op, cues[index].meaning == "absolute")) continue;
                if (operation && operation != &op) { operation = nullptr; return; }
                operation = &op;
            }
        }
    }
    if (!operation) return;
    if (operation->usage) {
        static const auto roles = [this] {
            std::vector<std::vector<SourceConcepts::Word>> groups;
            for (const std::string_view family : {"work task job", "document manual", "command shell terminal",
                    "execute execution ran running", "session resume returning", "chart helm",
                    "evidence proof fact", "paragraph section passage", "package pack bundle",
                    "import dependency module", "script scripting", "save checkpoint persist"}) {
                auto& group = groups.emplace_back();
                for (auto& word : tokenize(family))
                    group.push_back({word.stem, std::string(family.substr(word.begin, word.end - word.begin))});
            }
            return groups;
        }();
        std::string context;
        // A noun in a multiword expression may refer to a different owner
        // than that noun in isolation. Use these cues only for locality.
        static const re2::RE2 worktree(R"((?i:\b(?:worktree|working (?:tree|copy))\b))");
        static const re2::RE2 resumption(R"((?i:\b(?:resume|continue|restart|pick up)\s+(?:my |our |the )?(?:work|working|session|progress)\b))");
        static const re2::RE2 execution(R"((?i:\b(?:(?:task|job|script|process|command)\s+(?:run|ran|runs)|(?:a|the|each|last|actual)\s+run)\b))");
        const auto add = [&](std::string_view term) {
            if (!context.empty()) context += " OR ";
            context += '"';
            context += term;
            context += '"';
        };
        if (re2::RE2::PartialMatch(question, worktree)) add("worktree");
        if (re2::RE2::PartialMatch(question, resumption)) { add("resume"); add("session"); }
        if (re2::RE2::PartialMatch(question, execution)) add("execution");
        for (const auto& token : tokenize(context)) owner_stems.insert(token.stem);
        for (const auto& group : roles) {
            if (std::none_of(group.begin(), group.end(), [&](const auto& key) { return words.contains(key.stem); })) continue;
            for (const auto& term : group) {
                if (!words.contains(term.stem)) owner_stems.insert(term.stem);
                if (operation->anchors.contains(term.stem) || operation->evidence.contains(term.stem)) continue;
                add(term.spelling);
            }
        }
        // Very common operations need a separate topic in the same
        // partition. This clause never admits a row on its own.
        if (operation->constraints.contextual && !context.empty())
            focused_operation = operation->expression + " AND (" + context + ")";
    }
    // A derived noun can suggest its module name (e.g. ownership -> owner).
    // This weak signal must never admit a candidate on its own.
    for (const auto& word : vocabulary) {
        for (const std::string_view suffix : {"ship", "hood", "ness", "ment"}) {
            if (!word.spelling.ends_with(suffix) || word.spelling.size() < suffix.size() + 4) continue;
            const auto base = std::string_view(word.spelling).substr(0, word.spelling.size() - suffix.size());
            for (auto& token : tokenize(base))
                if (!words.contains(token.stem)) owner_stems.insert(std::move(token.stem));
        }
    }
}

// A name can distinguish otherwise similar operations, but cannot
// substitute for executable evidence from the same declaration.
unsigned SourcePassageQuery::operation_owner(std::string_view name) const {
    if (!scoped_operation()) return 0;
    bool same_topic = false, other = false;
    const auto tokens = tokenize(split_case(name));
    for (const auto& word : tokens) {
        if (operation->anchors.contains(word.stem) ||
            std::find(operation->subject.begin(), operation->subject.end(), word.stem) != operation->subject.end())
            same_topic = true;
        else if (words.contains(word.stem) || owner_stems.contains(word.stem)) other = true;
    }
    // A modifier adjacent to the noun is more specific than two words
    // anywhere in the question. Only the noun may use an alternative
    // spelling ("invoice record" can support "invoice_row").
    bool compound = false;
    if (operation->constraints.owner == Owner::named) {
        for (std::size_t i = 1; i < tokens.size() && !compound; ++i) {
            if (!operation->evidence.contains(tokens[i].stem)) continue;
            const auto modifier = words.find(tokens[i - 1].stem);
            if (modifier == words.end()) continue;
            for (const auto& term : operation->evidence) {
                const auto noun = words.find(term);
                if (noun != words.end() && adjacent_words(modifier->second, noun->second)) compound = true;
            }
        }
    }
    return (same_topic ? 8U : 0U) + (other ? 6U : 0U) + (compound ? 4U : 0U);
}

bool SourcePassageQuery::scoped_operation() const { return operation && operation->usage; }
bool SourcePassageQuery::accepts_declaration_starts() const {
    return operation && (requests_properties() || operation->constraints.owner != Owner::observed ||
                         operation->constraints.proof != Proof::use);
}
bool SourcePassageQuery::eligible_owner(std::string_view name, BehaviorMask traits) const {
    // Skip impossible probes before spending a projection. A zero mask
    // means unknown. A positive match still needs the actual operands.
    if (operation && traits) {
        static const auto separator = behavior_word("slash").all;
        static const auto comparison = behavior_word("compare").all;
        const auto proof = operation->constraints.proof;
        if (proof == Proof::prefix && !(traits & separator)) return false;
        if ((proof == Proof::compare_members || proof == Proof::compare_keys) &&
            !(traits & comparison)) return false;
    }
    if (!operation || operation->constraints.owner != Owner::named) return true;
    const auto tokens = tokenize(split_case(name));
    return std::any_of(tokens.begin(), tokens.end(), [&](auto& token) { return operation->anchors.contains(token.stem); });
}

const std::string& SourcePassageQuery::operation_expression() const {
    static const std::string empty;
    if (!focused_operation.empty()) return focused_operation;
    return operation ? operation->expression : empty;
}

// Only comments at the beginning of a physical line can explain the
// adjacent implementation. Stop at a blank line, example, or code boundary.
namespace {
bool excluded_explanation(std::string_view note) {
    static const re2::RE2 excluded(R"((?i:\b(?:obsolete|deprecated|superseded|historical|retired|formerly|no longer|do not|example|todo|fixme)\b))");
    return re2::RE2::PartialMatch(note, excluded);
}

void explanations(std::string_view text, std::string_view code, const auto& visit) {
    static const re2::RE2 comments(R"rx((?m)((?:^[ \t]*(?://|#)[ \t]+[^\n]+\n)+))rx");
    re2::StringPiece rest(text), note;
    while (re2::RE2::FindAndConsume(&rest, comments, &note)) {
        if (note.size() > 384 || excluded_explanation(note)) continue;
        const auto begin = static_cast<std::size_t>(note.data() - text.data());
        const auto statement = begin + note.size();
        const auto next = code.find('\n', statement);
        const auto line = code.substr(statement, next - statement);
        if (line.find_first_of("({=:") == line.npos) continue;
        // A marker inside a multiline string or a block of commented sample
        // code cannot lend its vocabulary to the following operation.
        if (note.find_first_of("{}") != note.npos) continue;
        visit(std::string_view(note), begin, next == code.npos ? code.size() : next + 1);
    }
}
}

bool SourcePassageQuery::describes_next_line(std::string_view text) const {
    if (!descriptive_question || (text.find("//") == text.npos && text.find("/**") == text.npos &&
                                  text.find('#') == text.npos)) return false;
    // Match a contiguous comment at the boundary, never a distant note or
    // a single repeated keyword. Keep terms from paths and aliases out.
    static const re2::RE2 tail(R"rx((?m)^([ \t]*(?:/\*\*(?:[^*]|\*+[^*/])*\*+/[ \t]*|(?://+|#)[ \t]+[^\n]+(?:\n[ \t]*(?://+|#)[ \t]+[^\n]+)*)(?:\r?\n)?)\z)rx");
    re2::StringPiece note;
    if (!re2::RE2::PartialMatch(text, tail, &note) || note.size() > 384 || excluded_explanation(note) ||
        note.find_first_of("{}") != note.npos) return false;
    return matches_description(note);
}

bool SourcePassageQuery::matches_description(std::string_view text) const {
    if (!descriptive_question) return false;
    std::uint64_t found = 0;
    for (const auto& token : tokenize(text)) {
        if (auto it = words.find(token.stem); it != words.end()) found |= std::uint64_t{1} << it->second;
    }
    return std::popcount(found) >= 2;
}

unsigned SourcePassageQuery::explanation_score(std::string_view text) const {
    unsigned best = 0;
    const auto code = source_code_only(text);
    explanations(text, code, [&](std::string_view note, std::size_t, std::size_t) {
        const auto count = std::popcount(terms(note).exact);
        if (count < 4) return;
        const auto body = terms(code);
        best = std::max(best, static_cast<unsigned>(3 * count + std::popcount(body.exact)));
    });
    return best;
}

namespace {
// Input begins just after the opening delimiter in masked code.
std::size_t closing(std::string_view input, char open, char close) {
    int depth = 1;
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == open) ++depth;
        if (input[i] == close && --depth == 0) return i;
    }
    return input.npos;
}

// A line range can include a neighboring declaration on the same line.
// Require a named signature and skip its defaults. Accept an unfinished
// body at the excerpt boundary but no code after a complete body.
std::string_view operation_body(std::string_view code, std::string_view declaration, bool start_only) {
    const auto open = code.find('(');
    if (open == code.npos || !mentions_identifier(code.substr(0, open), declaration)) return {};
    if (start_only) {
        const auto last = code.find_last_not_of(" \t\r\n", open - 1);
        if (last == code.npos || !code.substr(0, last + 1).ends_with(declaration)) return {};
    }
    code.remove_prefix(open + 1);
    const auto end = closing(code, '(', ')');
    if (end == code.npos) return {};
    code.remove_prefix(end + 1);
    const auto start = code.find_first_of(";{}");
    if (start == code.npos || code[start] != '{') return {};
    code.remove_prefix(start + 1);
    const auto stop = closing(code, '{', '}');
    if (stop != code.npos) {
        const auto next = code.find_first_not_of(" \t\r\n;", stop + 1);
        if (next != code.npos && (!start_only || next < code.find('\n', stop))) return {};
    }
    return code.substr(0, stop);
}

// A guard is useful only when the operation is tested in its condition.
// A later unrelated conditional in the same function is not evidence.
bool condition_tests(std::string_view code, const re2::RE2& usage, bool rejection) {
    static const re2::RE2 keyword(R"(\b(?:if|guard|require|assert|unless|while)\s*(?:constexpr\s*)?\()");
    // Accept an error branch or its inverse, an early success followed
    // immediately by a failure. Do not borrow an unrelated later throw.
    static const re2::RE2 failure(
        R"(^\s*(?:(?:\{\s*return\s*;\s*\}|return\s*;)\s*|\{?\s*)(?:throw|raise|fail|reject|error)(?:\b|_))");
    re2::StringPiece input(code);
    while (re2::RE2::FindAndConsume(&input, keyword)) {
        const auto end = closing(input, '(', ')');
        if (end != input.npos && re2::RE2::PartialMatch(input.substr(0, end), usage) &&
            (!rejection || re2::RE2::PartialMatch(input.substr(end + 1), failure))) return true;
    }
    return false;
}

// A pair of operations in the same body can still be unrelated. Bind
// the operands themselves, using only the bytes of this one excerpt.
bool proves(std::string_view body, const re2::RE2& usage, Proof proof, bool guard) {
    re2::StringPiece rest(body), a, b, c, d;
    switch (proof) {
    case Proof::compare_keys:
    case Proof::compare_members:
        while (re2::RE2::FindAndConsume(&rest, usage, &a, &b, &c, &d))
            if (b == d && (proof == Proof::compare_keys ? a == c : a != c)) return true;
        return false;
    case Proof::fallback:
        if (!re2::RE2::FindAndConsume(&rest, usage, &a, &b)) return false;
        return re2::RE2::FindAndConsume(&rest, usage, &c, &d) && a != c && b == d;
    case Proof::translation:
        while (re2::RE2::FindAndConsume(&rest, usage, &a, &b))
            if (a == b) return true;
        return false;
    case Proof::rejection:
        return condition_tests(body, usage, true);
    case Proof::prefix: {
        // A slash class marker is created by the masker only for a
        // single-character comparison or a prefix/suffix predicate.
        static const re2::RE2 predicate(R"(\breturn\s+([^;{}]+))");
        while (re2::RE2::FindAndConsume(&rest, predicate, &a))
            if (re2::RE2::PartialMatch(a, usage)) return true;
        return condition_tests(body, usage, false);
    }
    case Proof::use:
        return guard ? condition_tests(body, usage, false) : re2::RE2::PartialMatch(body, usage);
    }
    return false;
}

// Only the visible prefix can bind a read. Track a direct lookup and
// one local alias of its value. An unrelated reassignment breaks the link.
bool lookup_result(std::string_view prefix, std::string_view receiver) {
    static const re2::RE2 assignment(R"(\b(\w+)\s*=\s*)");
    static const re2::RE2 lookup(R"(^(?:\w+(?:\.|->))+(?:find|lookup)\s*\()");
    static const re2::RE2 alias(R"(^&?\s*(\w+)(?:(?:\.|->)(?:second|value))?\s*;)");
    re2::StringPiece rest(prefix), name, source;
    std::set<std::string_view> producers;
    bool bound = false;
    while (re2::RE2::FindAndConsume(&rest, assignment, &name)) {
        if (rest.starts_with("=") || rest.starts_with(">")) continue;
        const bool direct = re2::RE2::PartialMatch(rest, lookup);
        if (name == receiver)
            bound = direct || (re2::RE2::PartialMatch(rest, alias, &source) && producers.contains(source));
        if (direct) producers.insert(name);
        else producers.erase(name);
    }
    return bound;
}
} // namespace

SourcePassageQuery::OperationHit SourcePassageQuery::operation_match(
        std::string_view text, std::string_view path, std::string_view declaration, bool start_only) const {
    if (!operation) return {};
    auto code = operation->constraints.proof == Proof::prefix ? behavior_code(text) : source_code_only(text);
    OperationHit hit;
    if (operation->usage) {
        if (!eligible_owner(declaration)) return {};
        const auto body = operation_body(code, declaration, start_only);
        if (body.empty() || !proves(body, *operation->usage, operation->constraints.proof, guard_question) ||
            (operation->companion && !re2::RE2::PartialMatch(body, *operation->companion))) return {};
        if (properties) {
            static const re2::RE2 write(R"(\b(\w+)(?:\.|->)(\w+)\s*=[^=])");
            static const re2::RE2 read(R"((?:\breturn\s+|[^=!<>]=\s*)(\w+)(?:\.|->)(\w+)\s*;)");
            const auto& pattern = operation->constraints.access == Access::assign ? write : read;
            re2::StringPiece remaining(body), object, field;
            std::map<std::string_view, unsigned> observed;
            bool satisfied = false;
            while (re2::RE2::FindAndConsume(&remaining, pattern, &object, &field)) {
                auto spelling = split_case(field);
                std::replace(spelling.begin(), spelling.end(), '_', ' ');
                const auto matching = property_mask(spelling) & properties;
                if (!matching) continue;
                if (operation->constraints.access == Access::read &&
                    !lookup_result(body.substr(0, static_cast<std::size_t>(object.data() - body.data())), object)) continue;
                auto& known = observed[object];
                known |= matching;
                if ((known & properties) == properties) { satisfied = true; break; }
            }
            if (!satisfied) return {};
        }
        if (start_only) {
            const auto stop = static_cast<std::size_t>(body.data() - code.data()) + body.size();
            if (stop < code.size()) {
                const auto newline = code.find('\n', stop);
                if (newline == code.npos) return {};
                hit.end = newline + 1;
                text = text.substr(0, hit.end);
                code.resize(hit.end);
            }
        }
    }
    std::set<std::string_view> primary, context, original;
    const auto tokens = tokenize(split_case(code));
    if (!operation->qualifiers.empty() && std::none_of(tokens.begin(), tokens.end(),
            [&](const auto& word) { return operation->qualifiers.contains(word.stem); })) return {};
    for (const auto& token : tokens) {
        if (operation->anchors.contains(token.stem)) primary.insert(token.stem);
        else if (operation->evidence.contains(token.stem)) context.insert(token.stem);
        if (words.contains(token.stem)) original.insert(token.stem);
    }
    if (context.empty() || (operation->usage && primary.empty())) return {};
    const auto direct = operation->usage ? std::min<std::size_t>(original.size(), 1) : original.size();
    unsigned detail = 0;
    if (!operation->usage && text != code) explanations(text, code, [&](std::string_view note, std::size_t begin, std::size_t end) {
        std::set<std::string_view> clues, support, exact;
        const auto comment = tokenize(split_case(note));
        for (const auto& word : comment) {
            if (operation->anchors.contains(word.stem)) clues.insert(word.stem);
            if (operation->evidence.contains(word.stem)) support.insert(word.stem);
            if (words.contains(word.stem)) exact.insert(word.stem);
        }
        if (clues.size() < 2 && (clues.empty() || exact.size() < 2 || support.size() < 2)) return;
        // A clue unique to the explanation needs a separate original word
        // in the very next statement. Show both, with whole physical lines.
        if (primary.empty()) {
            if (text[end - 1] != '\n') return;
            const auto line = std::string_view(code).substr(begin + note.size(), end - begin - note.size());
            const auto evidence = tokenize(split_case(line));
            if (std::none_of(evidence.begin(), evidence.end(), [&](const auto& word) {
                return words.contains(word.stem);
            })) return;
        }
        auto score = static_cast<unsigned>(5 * clues.size() + 2 * support.size() + 3 * exact.size());
        // An explanation adds less if it merely repeats markers in the code.
        if (!primary.empty()) {
            const bool adds_clue = std::any_of(clues.begin(), clues.end(), [&](auto word) { return !primary.contains(word); });
            if (!adds_clue || clues.size() < 2) score = std::min(score, 6U);
        }
        if (score <= detail) return;
        detail = score;
        if (primary.empty()) { hit.begin = begin; hit.end = end; }
    });
    if (primary.empty() && (!detail || !direct || context.size() < 2)) return {};
    const bool structural = operation->constraints.proof != Proof::use || !operation->qualifiers.empty();
    if (!direct && primary.size() + context.size() < 3 && !detail && !structural) return {};
    const auto owner = path.substr(path.rfind('/') + 1);
    auto owner_score = (operation->usage ? 3 : 8) * std::popcount(terms(owner).exact);
    if (!owner_stems.empty()) {
        const auto name = tokenize(split_case(owner));
        if (std::any_of(name.begin(), name.end(), [&](const auto& token) { return owner_stems.contains(token.stem); }))
            owner_score += 8;
    }
    // Checking a quote with front() and a slash with starts_with() is
    // still a single separator check. Never score the other prefix twice.
    const auto anchor_limit = operation->constraints.proof == Proof::prefix ? 1U : 2U;
    hit.strength = static_cast<unsigned>(6 * std::min<std::size_t>(primary.size(), anchor_limit) + 2 * context.size() +
                                      4 * direct + owner_score + detail);
    if (operation->usage) {
        // Look for the requested behavior inside the code itself. A utility
        // that calls a decoder need not handle any malformed input.
        const auto evidence = behavior & source_behavior(behavior_code(text));
        hit.strength += 8U * std::popcount(evidence) + 4U * std::popcount(specific_behaviors(evidence));
    }
    return hit;
}

} // namespace shin::context
