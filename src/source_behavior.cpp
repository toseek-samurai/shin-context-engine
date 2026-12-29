#include "source_behavior.h"
#include <algorithm>
#include <bit>
#include <re2/set.h>
#include <stdexcept>
#include <vector>

namespace shin::context {
namespace {
// Describe single operations, never complete questions or named owners.
// Keep weak control-flow shapes separate from discriminating API evidence.
enum class Label { predicate, subject };
struct Signal {
    std::string_view language;
    std::string_view code;
    bool specific = true;
    Label label = Label::predicate;
};
constexpr Signal signals[] = {
    {R"(blank|empty|missing|absent|nothing)", R"(\b(?:empty|isEmpty|isNullOrEmpty|isBlank)\s*\(|(?:length|size)\s*(?:\(\))?\s*={2,3}\s*0\b|!\w+\.length\b)", false},
    {R"(limit\w*|length|long|short|excess\w*|maximum|minimum|cap|many|few|bounds?)", R"(\b(?:size|length|count|capacity)\s*(?:\(\))?\s*(?:[<>]|!=)|\blen\s*\([^)]*\)\s*[<>])", false},
    {R"(prevent\w*|refus\w*|reject\w*|stop\w*|invalid|guard\w*|protect\w*|deni\w*|disallow\w*|avoid\w*)", R"(\b(?:throw|raise|require|assert)(?:\b|_)|\breturn\s+(?:(?:false|null|nullptr|None|undefined)\b|!))", false},
    {R"(compar\w*|same|equal\w*|differ\w*|match\w*|identical|disagree\w*)", R"(==|!=|\b(?:equals|compare|memcmp|strcmp)\s*\()", false},
    {R"(repeat\w*|iterat\w*|each|loops?|every|walk\w*)", R"(\b(?:for|while|foreach|for_each|forEach)\s*\()", false},
    {R"(leading|prefix\w*|first|begins?|beginning|starts?)", R"(\b(?:front|starts_with|startsWith|hasPrefix|first)\s*\(|\[\s*0\s*\])"},
    {R"(trailing|suffix\w*|last|ends?|ending)", R"(\b(?:back|ends_with|endsWith|hasSuffix|last|extension)\s*\(|\[\s*-1\s*\])"},
    {R"(digit\w*|numeric\w*|numbers?|decimal\w*)", R"(\b(?:isdigit|is_digit|isDigit|is_decimal|is_numeric|isAsciiDigit|isNumber|isNaN)\s*\(|\x01)", true, Label::subject},
    {R"(quotes?|quoted|quotation|delimiters?|unquote\w*)", R"(\b(?:unquote|quote|stripQuotes|unescape)\s*\(|\x02)"},
    {R"(slashes|slash|absolute|root|separators?|drive)", R"(\b(?:is_absolute|isAbsolute|isPathRooted|root_path|root_directory|isabs)\s*\(|\x03)"},
    {R"(trim\w*|whitespace|spaces?|padding)", R"(\b(?:trim|strip|isspace|trimStart|trimEnd|lstrip|rstrip|isWhitespace)\s*\()"},
    {R"(split\w*|clips?|clipped|truncat\w*|portion|slice\w*|extract\w*|strip\w*|remov\w*)", R"(\b(?:substr|substring|slice|splice|split|truncate|remove_prefix|remove_suffix)\s*\()"},
    {R"(upper\w*|lower\w*|case|capital\w*)", R"(\b(?:toUpperCase|toLowerCase|tolower|toupper|casefold|lower|upper|toLowerInvariant)\s*\()"},
    {R"(encod\w*|characters?|unicode|multibyte|utf\w*|codepoints?)", R"(\b(?:utf8proc_\w+|codePointAt|fromCodePoint|charCodeAt|TextDecoder|TextEncoder|decodeURIComponent|fromCharCode)\s*\()", true, Label::subject},
    {R"(malformed|broken|incorrect|failed|failure|invalid|errors?|corrupt\w*)", R"(\b(?:catch|throw|raise|errno|error_code|exception|unexpected)\b|\b\w+\s*(?:<\s*0|==\s*-1)\b|[-]1\s*[,}])", false},
    {R"(folder\w*|directory|directories|parent|sibling\w*|beside|neighbor\w*)", R"(\b(?:parent_path|parentDirectory|dirname|directory_iterator|getDirectoryName|readdir|opendir|listdir|mkdir)\s*\()", true, Label::subject},
    {R"(paths?|files?|filenames?|filesystem|disk)", R"(\b(?:path|filename|extension|file_size|is_directory|exists|symlink_status|ifstream|ofstream|openat|fopen|readFile|writeFile)\s*\(|\b(?:fs|filesystem)::\w+)", false, Label::subject},
    {R"(streams?|streaming|pipes?|stdin|piped)", R"(\b(?:istream|stdin|cin|STDIN_FILENO|ReadStream|InputStream|ReadFile|StreamReader)\b)", true, Label::subject},
    {R"(stdout|print\w*|console|output|terminal)", R"(\b(?:cout|stdout|STDOUT_FILENO|WriteLine|puts|printf|println)\b|\bconsole\.log\s*\()"},
    {R"(reads?|reading|buffers?|buffered|chunks?|blocks?|bytes?|batches|batch|incrementally)", R"(\b(?:gcount|fread|readinto|readline|readAllBytes|readChunk|readSync|read_exact)\s*\(|\.read\s*\()"},
    {R"(process|processes|programs?|pid|running)", R"(\b(?:getpid|_getpid|getCurrentProcessId|getProcessId|processId|getppid)\s*\(|\bprocess\.pid\b)", true, Label::subject},
    {R"(operating|unix|windows|platform\w*|portable|linux|macos|posix)", R"(\x04|\b(?:GetLastError|GetFileAttributesW|CreateFileW|openat|fstat|lstat|readlink|sysconf)\s*\()", true, Label::subject},
    {R"(parallel\w*|threads?|background|asynchronous\w*|concurren\w*)", R"(\b(?:jthread|thread|std::async|Task\.Run|Promise\.all|create_task|pthread_create|spawn|start_new_thread)\b)"},
    {R"(cancel\w*|interrupt\w*|abort\w*|stopp\w*|shutdown|terminat\w*)", R"(\b(?:abort|cancel|cancelled|canceled|stop_requested|isInterrupted|throwIfCancellationRequested|cancelAsync|AbortController|createLinkedTokenSource)\s*\(|\b(?:stop_token|cancellationToken|isCancellationRequested)\b)"},
    {R"(atomic\w*|lock\w*|synchron\w*|counter\w*|increments?|incrementing)", R"(\b(?:atomic|mutex|synchronized|lock_guard|unique_lock|scoped_lock|fetch_add|fetch_sub|compare_exchange_\w+|interlocked)\b)"},
    {R"(overflo\w*|maximum|largest|smallest|exhaust\w*|representable|ceiling)", R"(\b(?:numeric_limits|MAX_VALUE|MIN_VALUE|SIZE_MAX|INT_MAX|UINT_MAX|UINT64_MAX|MAX_SAFE_INTEGER)\b)"},
    {R"(bytes?|memory|size|storage|allocat\w*|capacity|space)", R"(\b(?:sizeof|capacity|reserve|malloc|calloc|realloc|byteLength|alloc|allocate)\b)", true, Label::subject},
    {R"(sort\w*|ordered|ordering|ordinal|alphabet\w*)", R"(\b(?:sort|sorted|stable_sort|orderBy|thenBy|orderByDescending|localeCompare|compareTo)\s*\()"},
    {R"(filter\w*|omit\w*|skip\w*|discard\w*|exclud\w*|drop\w*)", R"(\b(?:filter|where|remove_if|erase_if|filterNotNull|exclude)\s*\()"},
    {R"(insert\w*|register\w*|duplicate\w*|unique\w*|already|existing|conflict\w*|disagree\w*)", R"(\b(?:insert|emplace|try_emplace|putIfAbsent|tryAdd|distinct|unique|insert_or_assign)\s*\()"},
    {R"(look\w*|find\w*|search\w*|contains?|member\w*|present|includes?)", R"(\b(?:find|find_if|contains|includes|indexOf|tryGetValue|has|count|lookup|binary_search)\s*\()",false},
    {R"(clear\w*|reset\w*|erase\w*|forget\w*|discard\w*)", R"(\b(?:clear|reset|erase|remove|removeItem|delete|truncate)\s*\()"},
    {R"(date\w*|month\w*|calendar\w*|day\w*|week\w*|year\w*)", R"(\b(?:Date|DateOnly|DateTime|LocalDate|(?:get|set)(?:UTC)?(?:Date|Month|FullYear)|addMonths|addDays|fromDateTime)\s*\()", true, Label::subject},
    {R"(clock\w*|timestamp\w*|time|elapsed|duration|timing|latency)", R"(\b(?:now|utcNow|getTime|monotonic|time_since_epoch|time_point|steady_clock|duration_cast|stopwatch)\b)"},
    {R"(structured|json|deserializ\w*|serializ\w*|properties|property)", R"(\b(?:json|is_object|is_array|is_string|JsonSerializer|Object\.entries|Object\.fromEntries|JSON\.stringify|JSON\.parse)\b)", true, Label::subject},
    {R"(browser|address\w*|uri|urls?|links?|routes?)", R"(\b(?:url|uri|urlSearchParams|encodeURIComponent|decodeURIComponent|escapeDataString|location\.(?:origin|href)|pathname|searchParams)\b)", true, Label::subject},
    {R"(reply|replies|requests?|response\w*|headers?|status|http\w*|endpoint\w*)", R"(\b(?:statusCode|writeHead|contentType|headers|fetch|HttpRequest|HttpResponse|Response\.json|setHeader|addHeader|TypedResults)\b)", true, Label::subject},
    {R"(tree|children|child|parent|nested|nodes?|elements?|descendant\w*)", R"(\b(?:ts_node_\w*child\w*|child|children|childNodes|getChildren|firstChild|parentNode)\s*\()"},
    {R"(parser|parsing|parse|syntax|tokens?)", R"(\b(?:parse|ts_node_\w+|from_chars|parseFromString)\b)"},
    {R"(version\w*|releases?|older|old|newer|compatib\w*|upgrad\w*)", R"((?:(?:\b|_)version\w*\s*\(|(?:\b|_)version\b\s*[!=<>]))"},
    {R"(arguments?|parameters?|options?|flags?|command[ -]?line|cli)", R"(\b(?:argv|argc|args|argparse|getopt|arguments)\b)", true, Label::subject},
    {R"(integers?|convert\w*|conversion\w*)", R"(\b(?:parseInt|parseFloat|from_chars|strtol|strtod|stoi|atoi|toInt|tryParse|toNumber)\s*\()", true, Label::subject},
    {R"(arrays?|lists?|collections?|entries|sequences?|items?)", R"(\b(?:isArray|Array\.from|Object\.values|Object\.entries|ArrayList|toList|toArray|vector|List)\b)",false, Label::subject},
    {R"(name|names|identifier\w*|labels?|symbols?)", R"(\b\w*(?:identifier|symbol|name)\b|\b(?:isalpha|isalnum|is_ascii_\w+)\s*\()",false, Label::subject},
    {R"(whitelist\w*|punctuation|alphabet\w*|alphanumeric|printable|control|ascii)", R"(\b(?:isalpha|isalnum|isAsciiLetter|is_ascii_\w+|iscntrl|ispunct|isprint)\s*\(|\b(?:char|character)\.is(?:control|letter|letterordigit|punctuation)\b|\x05)"},
    {R"(libraries|package\w*|modules?|import\w*|dependenc\w*)", R"(\b\w*(?:module|import|dependency)\w*\b)",false, Label::subject},
    {R"(builds?|compil\w*|binary|binaries|built|compiled)", R"((?:\b|_)(?:version|build|binary|generator)(?:\b|_))",false, Label::subject},
    {R"(folders?|workspaces?|repositor\w*|directories|projects?)", R"((?:\b|_)(?:project|repo|workspace|directory)(?:\b|_))",false, Label::subject},
    {R"(scan\w*|list\w*|inventory|enumerat\w*|discover\w*)", R"((?:\b|_)(?:scan|list|enumerate|discover)(?:_\w+)?\s*\()",false},
    {R"(bounds?|bounded|ceiling|excess\w*|maximum|minimum|limit\w*|old|newer|at least)", R"((?:\b|_)(?:minimum|maximum|limit|budget|threshold|capacity)(?:\b|_))",false},
    {R"(xml|descriptor\w*|markup)", R"(\b(?:xml_document|load_buffer|load_string|fromXML|DOMParser|XDocument)\b)", true, Label::subject},
};
static_assert(std::size(signals) <= 64);

class Matcher {
public:
    explicit Matcher(bool question) : set(options(), re2::RE2::UNANCHORED) {
        for (const auto& signal : signals) {
            const auto pattern = question ? "\\b(?:" + std::string(signal.language) + ")\\b" : std::string(signal.code);
            const int index = set.Add(pattern, nullptr);
            if (index < 0) throw std::logic_error("Invalid behavior expression.");
            if (signal.label == Label::subject) subjects |= BehaviorMask{1} << index;
            if (signal.specific) specific |= BehaviorMask{1} << index;
        }
        if (!set.Compile()) throw std::logic_error("Invalid behavior expression set.");
    }
    BehaviorMask match(std::string_view text) const {
        std::vector<int> matches;
        if (!set.Match(text, &matches)) return 0;
        BehaviorMask result = 0;
        for (const auto bit : matches) result |= BehaviorMask{1} << bit;
        return result;
    }
    BehaviorMask specific = 0, subjects = 0;
private:
    static re2::RE2::Options options() {
        re2::RE2::Options opt;
        opt.set_case_sensitive(false);
        opt.set_max_mem(4 << 20);
        return opt;
    }
    re2::RE2::Set set;
};

const Matcher& language() {
    static const Matcher matcher(true);
    return matcher;
}

const Matcher& operations() {
    static const Matcher matcher(false);
    return matcher;
}
}

BehaviorMask requested_behavior(std::string_view question) {
    const auto mask = language().match(question);
    return (mask & language().specific) && std::popcount(mask) >= 2 ? mask : 0;
}

BehaviorMask source_behavior(std::string_view code) {
    // The name of the declaring function is not a call made by its body.
    // Exclude the entire declarator prefix but keep the parameter types.
    const auto start = code.find_first_of("(=");
    return start == code.npos ? 0 : operations().match(code.substr(start + 1));
}

BehaviorMask call_behavior(std::string_view call) {
    return operations().match(call.substr(call.rfind('_') + 1));
}

BehaviorWord behavior_word(std::string_view word) {
    const auto mask = language().match(word);
    return {mask, mask & language().specific};
}

BehaviorMask behavior_subjects(BehaviorMask mask) {
    return mask & language().subjects;
}

BehaviorMask specific_behaviors(BehaviorMask mask) {
    return mask & language().specific;
}

int behavior_score(BehaviorMask wanted, BehaviorMask found) {
    const auto matched = wanted & found;
    const auto count = std::popcount(matched);
    const auto anchors = std::popcount(specific_behaviors(matched));
    if (count < 2 || anchors < 1 || (count == 2 && anchors < 2)) return 0;
    // A specific call or predicate is stronger than a common guard. Prefer
    // a focused implementation when an unrelated utility also hits a pair.
    return std::min(count, 4) * 2 + std::min(anchors, 3) * 4 + 4 * count / std::popcount(found);
}
} // namespace shin::context
