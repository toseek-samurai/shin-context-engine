#include "source_implementation.h"
#include "context_internal.h"
#include "source_evidence.h"
#include "source_passage.h"
#include "source_query_terms.h"
#include "source_read.h"
#include "source_syntax.h"

#include <algorithm>
#include <bit>
#include <re2/re2.h>
#include <tuple>

namespace shin::context {
namespace {
constexpr std::size_t max_records = 64, max_members = 4, max_member_bytes = 4096, max_excerpt = 1024;
constexpr int max_member_lines = 160;

std::string_view file_stem(std::string_view path) {
    const auto name = path.substr(path.rfind('/') + 1);
    return name.substr(0, name.rfind('.'));
}

bool type_declaration(const FactRow& fact) {
    const auto& kind = fact.record_type;
    return kind.ends_with("-class") || kind.ends_with("-record") || kind.ends_with("-struct") ||
           kind.ends_with("-enum") || kind.ends_with("-interface");
}

bool encloses(const FactRow& outer, const FactRow& inner) {
    return outer.start_line < inner.start_line && inner.end_line <= outer.end_line;
}

struct Member {
    const FactRow* fact;
    std::size_t begin;
    std::string code;
    std::size_t body;
    bool named;
};

// A call spelling can connect two excerpts for ranking. It is never a
// resolved edge. In particular, another receiver's method is insufficient.
bool calls(std::string_view code, std::string_view name) {
    static const re2::RE2 call(R"((?:^|[^\w.$:])(?:this\.)?([\w$]+)\s*\()");
    std::string_view callee;
    while (re2::RE2::FindAndConsume(&code, call, &callee)) if (callee == name) return true;
    return false;
}

struct Evidence {
    std::uint64_t terms = 0, pairs = 0, keys = 0;
    bool partner = false;

    void include(const Evidence& other) {
        terms |= other.terms;
        pairs |= other.pairs;
        keys |= other.keys;
        partner |= other.partner;
    }
    int score() const {
        return std::popcount(terms | keys) + std::popcount(pairs) + std::popcount(keys);
    }
};

Evidence line_evidence(const SourcePassageQuery& words, std::string_view question, std::string_view text,
                       std::string_view code, std::uint64_t topics, std::string_view partner) {
    Evidence result;
    result.terms = words.word_bits(code) & topics;
    result.partner = !partner.empty() && calls(code, partner);
    // Two requested identifiers used together in an operation are stronger
    // than isolated mentions. Repetition contributes no extra votes.
    static const re2::RE2 operation(R"(([\w$]+)\s*(?:\.|::|->)\s*([\w$]+)\s*\()");
    auto rest = code;
    std::string_view left, right;
    while (re2::RE2::FindAndConsume(&rest, operation, &left, &right)) {
        const auto a = words.word_bits(left) & topics, b = words.word_bits(right) & topics;
        if (a && b && std::popcount(a | b) > 1) result.pairs |= a | b;
    }
    // A quoted field name can support the operation that actually uses it.
    // Check the opener in code so examples in comments and strings cannot vote.
    static const re2::RE2 argument(R"rx(\(\s*"([a-zA-Z_]\w{1,79})"\s*[,\)])rx");
    rest = text;
    std::string_view key;
    while (re2::RE2::FindAndConsume(&rest, argument, &key)) {
        const auto pos = text.rfind('(', static_cast<std::size_t>(key.data() - text.data()));
        if (code[pos] == '(' && mentions_identifier(question, key)) result.keys |= words.word_bits(key) & topics;
    }
    return result;
}

struct Choice {
    const Member* member = nullptr;
    std::size_t first = 0, last = 0;
    Evidence evidence;
};

// Compare only evidence that fits. Leave room after a matching call for
// multiline arguments and callbacks. Prefer the header on remaining ties.
Choice choose(const Member& member, const SourcePassageQuery& words, std::string_view question,
              const std::string& masked, const std::vector<std::size_t>& offsets, std::uint64_t topics,
              std::string_view partner = {}) {
    const auto first = static_cast<std::size_t>(member.fact->start_line - 1);
    const auto last = static_cast<std::size_t>(member.fact->end_line);
    std::vector<Evidence> lines;
    for (auto i = first; i < last; ++i) {
        const auto begin = std::max(offsets[i], member.begin + member.body);
        const auto end = offsets[i + 1];
        if (begin >= end) lines.emplace_back();
        else lines.push_back(line_evidence(words, question, std::string_view(masked).substr(begin, end - begin),
            std::string_view(member.code).substr(begin - member.begin, end - begin), topics, partner));
    }
    Choice best;
    std::tuple<bool, int, bool> best_rank{};
    for (auto start = first; start < last; ++start) {
        Evidence evidence;
        auto stop = start;
        auto anchor_end = offsets[start];
        while (stop < last && offsets[stop + 1] - offsets[start] <= max_excerpt) {
            const auto& line = lines[stop - first];
            if (line.partner || (!evidence.partner && (line.pairs || line.keys))) anchor_end = offsets[stop + 1];
            evidence.include(line);
            ++stop;
        }
        if (stop == start || (start != first && !evidence.score() && !evidence.partner)) continue;
        const auto rank = std::tuple(evidence.partner, evidence.score(),
                                     stop == last || offsets[stop] - anchor_end >= max_excerpt / 4);
        if (!best.member || rank > best_rank) {
            best = {&member, start, stop, evidence};
            best_rank = rank;
        }
        if (stop == last) break;
    }
    return best;
}
} // namespace

// Restrict state queries to real selector ranges in the leading stylesheet.
// Preserve lexical ranking for ambiguous targets and incomplete syntax.
void refine_style_window(std::string_view question, const std::string& path, const std::string& content,
                         Json& row) {
    if (content.size() > 64 * 1024 || !path.ends_with(".css")) return;
    static const re2::RE2 state(R"(\b(focus-visible|focus-within|focus|hover|disabled|checked|invalid|required|active|visited|selected)\b)");
    std::string_view token, input = question;
    if (!re2::RE2::FindAndConsume(&input, state, &token)) return;
    const auto key = ":" + std::string(token);
    // Preserve an explicit CSS subject. A different control sharing the
    // same state cannot replace the leading text match.
    static const re2::RE2 named(R"(([.#][A-Za-z_-][\w-]*):([\w-]+))");
    std::string_view subject, name, pseudo, rest = question;
    while (re2::RE2::FindAndConsume(&rest, named, &name, &pseudo)) {
        if (pseudo != token || (!subject.empty() && name != subject)) return;
        subject = name;
    }
    std::string_view other;
    while (re2::RE2::FindAndConsume(&input, state, &other)) if (other != token) return;
    if (content.find(key) == content.npos) return;
    const auto syntax = inspect_source_syntax(content, path);
    if (!syntax.complete) return;
    const auto offsets = source_line_offsets(content);
    const auto after = [&](int end) {
        return static_cast<std::size_t>(end) < offsets.size() ? offsets[end] : content.size();
    };
    int first = 0, last = 0;
    for (const auto& decl : syntax.declarations) {
        if (decl.kind != "selector") continue;
        auto selector = std::string_view(decl.name);
        if (selector.find(key) == selector.npos) continue;
        if (selector.find('\\') != selector.npos || selector.find("/*") != selector.npos) return;
        bool matched = false;
        char quote = 0;
        for (std::size_t i = 0; i < selector.size(); ++i) {
            const auto c = selector[i];
            if (quote) { if (c == quote) quote = 0; continue; }
            if (c == '"' || c == '\'') { quote = c; continue; }
            if (c != ':' || !selector.substr(i).starts_with(key) ||
                !selector.substr(0, i).ends_with(subject)) continue;
            const auto end = i + key.size();
            if (end < selector.size() && (is_ascii_alnum(selector[end]) || selector[end] == '-' ||
                selector[end] == '_' || static_cast<unsigned char>(selector[end]) >= 128)) continue;
            matched = true;
            break;
        }
        if (!matched) continue;
        if (decl.start_line < 1 || static_cast<std::size_t>(decl.start_line) > offsets.size()) return;
        if (!first) first = decl.start_line;
        // Do not replace an existing match with a distant, arbitrary one.
        if ((last && decl.start_line > last + 2) || after(decl.end_line) - offsets[first - 1] > max_excerpt)
            return;
        last = std::max(last, decl.end_line);
    }
    if (!first) return;
    const auto begin = offsets[first - 1], end = after(last);
    if (begin >= end || (row.at("byte_start") <= begin && row.at("byte_end") >= end)) return;
    row.update({{"start_line", first}, {"end_line", last}, {"byte_start", begin}, {"byte_end", end},
                {"span_hash", fnv1a64(std::string_view(content).substr(begin, end - begin))},
                {"range_origin", "implementation-window"}});
}

MemberQuestion MemberQuestion::parse(std::string_view question, const std::string& path, QuestionIntent intent) {
    if (intent != QuestionIntent::implementation && intent != QuestionIntent::definition &&
        intent != QuestionIntent::lookup) return {};
    if (!source_program_path(path) || !source_implementation_candidate(path)) return {};
    // A qualified type can be declared in a file with a different name.
    // A bare type requires an independent match against the leading file.
    MemberQuestion result;
    const auto stem = file_stem(path);
    const bool named_file = !stem.empty() && is_ascii_upper(stem.front()) && mentions_identifier(question, stem);
    if (named_file) result.owner = stem;
    static const re2::RE2 qualified(R"(\b([A-Z][\w$]{0,127})(?:[.#]|::)([A-Za-z_$][\w$]{0,127})\b)");
    std::string_view type, member;
    while (re2::RE2::FindAndConsume(&question, qualified, &type, &member)) {
        if (named_file && type != stem) continue;
        // A file suffix in the question is not a member selector.
        if (named_file && path.substr(path.rfind('.') + 1) == member) continue;
        if (!result.owner.empty() && result.owner != type) return {};
        result.owner = type;
        append_unique_string(result.names, std::string(member));
        if (result.names.size() > 2) return {};
    }
    if (intent != QuestionIntent::implementation && result.names.empty()) return {};
    return result;
}

void MemberQuestion::refine(const RuntimeOptions& options, std::string_view question,
                            const SourcePassageQuery& words, const std::string& masked,
                            Json& ranked) const {
    const auto path = ranked.front().at("path").get<std::string>();
    const auto probe = probe_generated_path(options, path, max_records);
    if (!probe.complete) return;
    const auto syntax = [](const FactRow& row) {
        return row.range_origin == "syntax" && row.status == "active" && row.source.starts_with("source-fact:") &&
               row.verification_level == "source-observed" && !row.symbol_name.empty() && !row.span_hash.empty();
    };
    const FactRow* type = nullptr;
    for (const auto& fact : probe.facts) {
        if (!syntax(fact) || !type_declaration(fact) || fact.symbol_name != owner) continue;
        if (type) return;
        type = &fact;
    }
    if (!type) return;
    const bool scoped = !names.empty();
    std::vector<const FactRow*> methods;
    for (const auto& fact : probe.facts) {
        if (!syntax(fact) || !encloses(*type, fact) ||
            !(fact.record_type.ends_with("-method") || fact.record_type.ends_with("-function"))) continue;
        if (std::any_of(probe.facts.begin(), probe.facts.end(), [&](const auto& outer) {
                return &outer != type && syntax(outer) && encloses(*type, outer) && encloses(outer, fact);
            })) continue;
        methods.push_back(&fact);
    }
    std::vector<std::size_t> offsets;
    auto topics = ~words.word_bits(owner);
    std::vector<Member> members;
    std::size_t probes = 0;
    const auto admit = [&](const FactRow& fact, bool named) {
        // Unusable or ambiguous candidates consume the same bounded work.
        ++probes;
        if (std::count_if(methods.begin(), methods.end(), [&](const auto* other) {
                return other->symbol_name == fact.symbol_name;
            }) != 1) return false;
        if (offsets.empty()) {
            offsets = source_line_offsets(masked);
            offsets.push_back(masked.size());
        }
        if (fact.start_line < 1 || fact.end_line < fact.start_line || fact.end_line - fact.start_line >= max_member_lines ||
            static_cast<std::size_t>(fact.end_line) >= offsets.size()) return false;
        const auto begin = offsets[fact.start_line - 1], end = offsets[fact.end_line];
        if (end - begin > max_member_bytes) return false;
        const auto span = std::string_view(masked).substr(begin, end - begin);
        if (fnv1a64(span) != fact.span_hash)
            throw_index_error("source-read-span-mismatch", "Selected declaration does not match its source bytes.", false);
        auto code = source_code_only(span);
        const auto brace = code.find('{');
        if (brace == code.npos || !mentions_identifier(std::string_view(code).substr(0, brace), fact.symbol_name))
            return false;
        members.push_back({&fact, begin, std::move(code), brace + 1, named});
        return true;
    };
    for (const auto* fact : methods) {
        const bool named = scoped ? std::find(names.begin(), names.end(), fact->symbol_name) != names.end()
                                  : mentions_identifier(question, fact->symbol_name);
        if (!named) continue;
        if (members.size() == 2 || !admit(*fact, true)) return;
        topics &= ~words.word_bits(fact->symbol_name);
    }
    if (members.empty() || (scoped && members.size() != names.size())) return;
    if (!scoped && members.size() == 1) {
        for (const auto* fact : methods) {
            const auto& caller = members.front();
            if (fact == caller.fact || !calls(std::string_view(caller.code).substr(caller.body), fact->symbol_name))
                continue;
            if (probes == max_members) { members.resize(1); break; }
            admit(*fact, false);
        }
    }
    std::vector<Choice> choices;
    for (const auto& member : members) {
        auto choice = choose(member, words, question, masked, offsets, topics);
        if (!choice.member && member.named) return;
        if (!member.named && !choice.evidence.pairs) continue;
        choices.push_back(choice);
    }
    if (choices.empty()) return;
    std::stable_sort(choices.begin(), choices.end(), [](const Choice& a, const Choice& b) {
        return a.evidence.score() > b.evidence.score();
    });
    const auto& best = choices.front();
    if (!scoped && !best.evidence.score() &&
        std::count_if(members.begin(), members.end(), [](const auto& item) { return item.named; }) < 2) return;
    if (!best.member->named && choices.size() > 1 &&
        choices[1].evidence.score() == best.evidence.score()) return;
    Json preferred = Json::array();
    const auto append = [&](const Choice& item) {
        const auto begin = offsets[item.first], end = offsets[item.last];
        preferred.push_back({{"path", path}, {"source_content_hash", ranked.front().at("source_content_hash")},
            {"span_hash", fnv1a64(std::string_view(masked).substr(begin, end - begin))},
            {"byte_start", begin}, {"byte_end", end}, {"start_line", item.first + 1}, {"end_line", item.last},
            {"range_origin", item.first == static_cast<std::size_t>(item.member->fact->start_line - 1) ?
                "implementation-window" : "implementation-detail"}, {"target_symbol", item.member->fact->symbol_name}});
    };
    append(best);
    for (std::size_t i = 1; i < choices.size(); ++i) {
        const auto& other = *choices[i].member;
        if (!other.named && (!best.member->named || !(choices[i].evidence.pairs & ~best.evidence.terms))) continue;
        const auto part = choose(other, words, question, masked, offsets, topics, best.member->fact->symbol_name);
        if (part.member && (part.last <= best.first || part.first >= best.last)) append(part);
        break;
    }
    for (auto& row : ranked) {
        if (preferred.size() >= 8) break;
        if (row.at("path") != path) preferred.push_back(std::move(row));
    }
    ranked = std::move(preferred);
}
} // namespace shin::context
