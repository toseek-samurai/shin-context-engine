#include "source_passage.h"
#include "source_evidence.h"
#include <algorithm>
#include <bit>
#include <re2/re2.h>

namespace shin::context {
namespace {

// Each row represents one software concept. No rule names a target, path
// or combination of topics. Only the current project can supply a pairing.
struct Concept {
    std::string_view language;
    std::string_view technical;
    bool subject;
};
constexpr Concept terminology[] = {
    {"question ask enquiry", "query", true},
    {"reply answer", "response", true},
    {"page paging pagination continuation", "cursor pagination", true},
    {"example sample", "sample example witness", true},
    {"widget control", "component", true},
    {"descriptor", "descriptor fd fileno", true},
    {"ram memory", "memory heap", true},
    {"integer numeric number", "integer numeric varint", true},
    {"parallel simultaneous concurrently", "parallel concurrent async", true},
    {"rules policy", "policy profile", true},
    {"permission privilege", "permission access", true},
    {"dependency relationship", "dependency edge", true},
    {"settings preferences", "configuration config", true},
    {"deadline timeout", "deadline timeout", true},
    {"notification event", "event notification", true},
    {"expiry expire", "expiry expiration ttl", true},
    {"history journal", "history journal", true},
    {"repository workspace", "repository workspace", true},
    {"archive compressed", "archive compression", true},
    {"library package", "module package", true},
    {"endpoint address", "endpoint url uri", true},
    {"thread worker", "worker thread", true},
    {"distance level", "depth level", false},
    {"identifier name", "identifier symbol name", false},
    {"function procedure routine", "method symbol", false},
    {"quota cap limit many", "limit max maximum budget", false},
    {"overflow excessive excess", "overflow exceed", false},
    {"count total amount together", "count total sum", false},
    {"size length long", "size length bytes", false},
    {"validation validate check guard verify reject", "validate verify check require", false},
    {"invalid malformed wrong bad", "invalid corrupt malformed mismatch", false},
    {"different mismatch", "mismatch different", false},
    {"refuse deny prevent", "reject invalid denied", false},
    {"occurs contains include mention", "mention contain include", false},
    {"repeat duplicate", "duplicate seen", false},
    {"continue resume remaining", "next remaining resume", false},
    {"close free release", "close free reset", false},
    {"store save retain", "save store retain", false},
    {"delete erase remove", "delete remove erase", false},
    {"combine merge", "combine merge aggregate", false},
    {"create generate", "create generate build", false},
    {"compare match equal", "compare match equal", false},
    {"convert transform", "convert transform map", false},
    {"send deliver", "send deliver dispatch", false},
    {"cancel interrupt", "cancel abort interrupt", false}
};

std::string alternatives(const std::string& left, const std::string& right) {
    return left.empty() || right.empty() ? std::string() : "(" + left + ") AND (" + right + ")";
}
}

void SourcePassageQuery::prepare_associations(const std::vector<SourceConcepts::Word>& vocabulary) {
    struct Field {
        std::vector<SourceConcepts::Word> terms;
        bool subject;
    };
    // Only fixed words are shared across queries, never project data.
    static const auto fields = [this] {
        std::map<std::string, Field, std::less<>> result;
        for (const auto& item : terminology) {
            Field field{{}, item.subject};
            for (const auto& token : tokenize(item.technical))
                field.terms.push_back({token.stem, std::string(item.technical.substr(token.begin, token.end - token.begin))});
            for (const auto& token : tokenize(item.language)) result.try_emplace(token.stem, field);
        }
        return result;
    }();
    static const re2::RE2 guard(R"(^(?:prevent|avoid|reject|refuse|deny|guard|limit|maximum|excess|stop|protect)\w*$)");
    if (vocabulary.size() > SourceConcepts::max_groups) return;
    std::uint32_t original = 0;
    for (std::size_t i = 0; i < vocabulary.size(); ++i) {
        const auto& word = vocabulary[i];
        guard_question |= re2::RE2::FullMatch(word.spelling, guard);
        const auto found = fields.find(word.stem);
        const auto mask = static_cast<std::uint32_t>(1) << i;
        if (found == fields.end()) {
            if (word.spelling.size() >= 4 && word.spelling.size() <= 80 &&
                word.spelling.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") == word.spelling.npos) {
                related.try_emplace(word.stem, Association{mask, word.spelling});
                original |= mask;
            }
            continue;
        }
        if (found->second.subject) subjects |= mask;
        else modifiers |= mask;
        for (const auto& term : found->second.terms)
            related.try_emplace(term.stem, Association{mask, term.spelling});
    }
    // An application noun has no prearranged entry. Let it anchor the
    // search only with independent qualifiers and require corroboration.
    if (!subjects && std::popcount(modifiers) >= 2 && original) {
        project_subject = true;
        subjects = original;
    }
    if (!subjects || !modifiers || related.size() > SourceConcepts::max_phrases) related.clear();
}

std::string SourcePassageQuery::association_expression(std::vector<unsigned char>& labels) const {
    std::string targets, other;
    for (bool subject : {true, false}) {
        auto& clause = subject ? targets : other;
        for (const auto& [stem, association] : related) {
            if (subject != static_cast<bool>(association.group & subjects)) continue;
            if (!clause.empty()) clause += " OR ";
            clause += '"' + association.spelling + '"';
            labels.push_back(static_cast<unsigned char>(std::countr_zero(association.group) | (subject ? SourceConcepts::subject_flag : 0)));
        }
    }
    return alternatives(targets, other);
}

SourcePassageQuery::AssociationHit SourcePassageQuery::association_match(std::string_view text, bool fallback) const {
    using Mask = std::uint32_t;
    struct Evidence {
        Mask votes = 0, indirect = 0, direct = 0;
    };
    const auto collect = [&](std::string_view part) {
        Evidence e;
        for (const auto& token : tokenize(split_case(part))) {
            const auto it = related.find(token.stem);
            if (it == related.end()) continue;
            e.votes |= it->second.group;
            if (!words.contains(token.stem)) e.indirect |= it->second.group;
            else e.direct |= it->second.group;
        }
        return e;
    };
    const auto code = source_code_only(text);
    Evidence source;
    Mask repeated = 0, head = 0, tail = 0;
    // A joined excerpt must still contain evidence on both sides after
    // clipping to whole lines. Keep up to 512 bytes from the first part.
    const auto boundary = text.size() <= 512 ? 0 : text.find('\n', text.size() - 513) + 1;
    int closest = 0;
    Mask conditions = 0, explained = 0, block_terms = 0;
    struct Checks {
        std::size_t begin = 0, first = 0, second = 0, end = 0;
    } checks, complete;
    std::size_t block = 0;
    int depth = 0;
    AssociationHit result;
    int agreement = 0;
    static const re2::RE2 guard(R"(\b(?:if|guard|assert|check|require)\s*\()");
    static const re2::RE2 comment(R"(^[ \t]*(?://|#)[ \t]+)");
    static const re2::RE2 example(R"((?i:\b(?:example|deprecated|obsolete|formerly|historical|todo|fixme)\b))");
    for (std::size_t pos = 0; pos < code.size();) {
        const auto end = code.find('\n', pos);
        const auto line = std::string_view(code).substr(pos, end - pos);
        const auto evidence = collect(line);
        repeated |= evidence.votes & source.votes;
        source.votes |= evidence.votes;
        if (end < 512 || (end == code.npos && code.size() <= 512)) head |= evidence.votes;
        if (pos >= boundary) tail |= evidence.votes;
        source.indirect |= evidence.indirect;
        source.direct |= evidence.direct;
        if (evidence.votes & subjects) {
            closest = std::max(closest, std::popcount(evidence.votes));
            if (re2::RE2::PartialMatch(line, guard)) {
                conditions |= evidence.votes;
                if (depth && (evidence.votes & modifiers)) {
                    if (!checks.first) checks.first = pos;
                    else if (!checks.second) checks.second = pos;
                }
            }
            agreement = std::max(agreement, std::popcount(evidence.direct & evidence.indirect));
        }
        // Pair a comment with alternate spellings only inside the same
        // complete braced block. Keep its lines together for compact views.
        if (depth == 0 && line.find('{') != line.npos) {
            block = pos;
            checks = Checks{pos};
            block_terms = explained = 0;
        }
        for (char c : line) {
            if (c == '{') ++depth;
            else if (c == '}' && depth) --depth;
        }
        block_terms |= evidence.indirect;
        const auto original = text.substr(pos, end - pos);
        if (depth && re2::RE2::PartialMatch(original, comment) && !re2::RE2::PartialMatch(original, example))
            explained |= collect(original).direct;
        if (!depth && checks.second && !complete.end && end != code.npos) {
            checks.end = end + 1;
            complete = checks;
        }
        if (!depth && !result.end && end != code.npos && line.find('}') != line.npos &&
            (explained & block_terms & subjects) && (explained & block_terms & ~subjects)) {
            result.begin = block;
            result.end = end + 1;
        }
        if (end == code.npos) break;
        pos = end + 1;
    }
    if (fallback && !conditions && !re2::RE2::PartialMatch(code, guard)) return {};
    if (std::popcount(source.votes) < 2 || !(source.votes & ~subjects)) return {};
    if (project_subject && (!(source.votes & subjects) || !source.indirect)) return {};
    // Match a compound diagnostic at an expression boundary. Its other
    // concept must also occur as code, outside strings and comments.
    static const re2::RE2 key(R"rx("([a-zA-Z][a-zA-Z0-9._-]*[-_.][a-zA-Z0-9._-]+)")rx");
    re2::StringPiece rest(text), value;
    Mask field = 0;
    std::string_view first_key;
    bool repeated_guard = false;
    while (re2::RE2::FindAndConsume(&rest, key, &value)) {
        const auto at = static_cast<std::size_t>(value.data() - text.data());
        if (value.size() > 96 || at < 2) continue;
        const auto before = text.find_last_not_of(" \t\r\n", at - 2);
        if (before == text.npos || text[before] != code[before] || std::string_view("([,=:").find(code[before]) == text.npos) continue;
        const auto signal = collect(value);
        if (!(signal.votes & subjects) || !(signal.votes & ~subjects) || !(signal.votes & source.votes)) continue;
        if (at + value.size() < 512) head |= signal.votes;
        if (at >= boundary) tail |= signal.votes;
        // Independent guards can enforce one rule on both a collection
        // and its members. A repeated message on its own earns no vote.
        if (guard_question && at > complete.first && at < complete.end && (signal.votes & modifiers)) {
            if (at < complete.second) first_key = value;
            else if (value == first_key) {
                repeated_guard = true;
                result.begin = complete.begin;
                result.end = complete.end;
            }
        }
        if (std::popcount(signal.votes) > std::popcount(field)) {
            field = signal.votes;
            result.diagnostic = std::string(value);
        }
    }
    const bool corroborated_block = result.end != 0;
    if (!source.indirect && !field) return {};
    if (!field && (!(source.votes & subjects) || closest < 2 || !repeated)) return {};
    // Preserve actual spellings. A candidate can supply a physical
    // declaration or use of a shared name, never an inferred call edge.
    static const re2::RE2 call(R"(\b([a-zA-Z_]\w{4,79})\s*\()");
    static const re2::RE2 opener(R"([^;{}()]*\)\s*(?:const\s*)?(?:noexcept\s*)?\{)");
    rest = code;
    while (result.calls.size() < 8 && re2::RE2::FindAndConsume(&rest, call, &value)) {
        if (value.find('_') == value.npos && value.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == value.npos) continue;
        if (!(collect(value).votes & subjects)) continue;
        auto after_name = rest;
        if (re2::RE2::Consume(&after_name, opener)) result.declaration = std::string(value);
        else result.calls.emplace_back(value);
    }
    result.topics = source.votes | field;
    if (!(result.topics & modifiers)) return {};
    result.supported = (field && conditions) || corroborated_block ||
        (!project_subject && closest >= 3 && std::popcount(repeated) >= 2);
    result.head_evidence = (head & subjects) && (head & ~subjects);
    if ((tail & subjects) && (tail & ~subjects)) result.tail = boundary;
    result.strength = static_cast<unsigned>(5 * std::popcount(source.votes) + 3 * std::popcount(source.indirect) +
        6 * std::popcount(source.direct) + 4 * std::popcount(source.indirect & source.direct) + 3 * std::popcount(repeated) + 5 * closest +
        7 * std::popcount(field) + (guard_question ? 8 : 2) * std::popcount(conditions) +
        8 * agreement + (repeated_guard ? 20 : 0));
    // Keep a complete implementation with two sources of support ahead
    // of a fragment that merely repeats the same terms.
    if (corroborated_block) result.strength *= 2;
    return result;
}

} // namespace shin::context
