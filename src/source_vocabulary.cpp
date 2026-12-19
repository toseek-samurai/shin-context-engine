#include "source_vocabulary.h"
#include "source_passage.h"
#include "source_evidence.h"
#include "source_query_terms.h"
#include "source_relations.h"
#include "source_terminology.h"
#include <algorithm>
#include <bit>
#include <re2/re2.h>

namespace shin::context {
namespace {

// The surrounding explanation must stand on its own. In particular a code
// span whose own spelling repeats the question cannot recommend itself.
struct DescriptionSupport {
    unsigned strength;
    bool has_terms;
};
DescriptionSupport support(const SourcePassageQuery& query, std::string_view description) {
    if (description.size() > 384) return {};
    static const re2::RE2 stale(R"((?i:\b(?:deprecated|obsolete|superseded|retired|formerly|historical|no longer|do not)\b))");
    if (re2::RE2::PartialMatch(description, stale)) return {};
    const auto terms = query.terms(description);
    const auto exact = std::popcount(terms.exact);
    const auto count = std::popcount(terms.groups);
    if (exact < 2) return {};
    const bool supported = count >= 3 && static_cast<std::size_t>(count * 3) >= query.concepts().size();
    return {supported ? static_cast<unsigned>(exact + count) : 0U, true};
}

} // namespace

// A native call without a typed target is only a retrieval clue. Restrict
// it to the file already under inspection and never synthesize an edge.
void SourceVocabulary::observe_local(const SourcePassageQuery& query, const std::string& path,
                                     std::string_view text) {
    if (!source_native_path(path) || text.find('(') == text.npos) return;
    const auto code = source_code_only(text);
    std::optional<SourceConcepts::Support> context;
    static const re2::RE2 call(
        R"((?m)(?:^|[=!(,?]|\breturn\b)[ \t]*([A-Za-z][A-Za-z0-9_]{4,79})[ \t]*\()");
    re2::StringPiece rest(code), name;
    while (re2::RE2::FindAndConsume(&rest, call, &name)) {
        if (name.find('_') == name.npos && name.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == name.npos) continue;
        const auto subject = query.terms(name);
        if (!subject.anchored()) continue;
        if (!context) context = query.terms(code);
        if (std::popcount(context->exact) < 2 || std::popcount(context->groups) < 3) return;
        const auto at = static_cast<std::size_t>(name.data() - code.data());
        const auto begin = code.rfind('\n', at) + 1;
        const auto line = std::string_view(code).substr(begin, code.find('\n', at) - begin);
        const auto statement = query.terms(line);
        const auto outside = context->exact & ~subject.groups;
        if (!outside && std::popcount(subject.exact) < 3) continue;
        const auto score = 3 * std::popcount(subject.exact) + std::popcount(subject.groups) +
            std::popcount(statement.exact) + std::popcount(outside);
        if (score > local_strength) {
            local = Target{path, std::string(name), 0};
            local_strength = score;
            local_tie = false;
        } else if (score == local_strength && (local->name != name || local->path != path)) local_tie = true;
    }
}

void SourceVocabulary::remember(std::string_view path, int line, std::string_view name,
                                unsigned strength, bool caller, std::string_view imported) {
    if (path.empty() || line < 1 || name.empty() || name.size() > 80 || strength < site.strength) return;
    if (strength == site.strength) {
        if (site.name != name || site.path != path || site.line != line || site.caller != caller) tied = true;
        return;
    }
    site = {std::string(path), std::string(name), line, strength, caller, std::string(imported)};
    tied = false;
}

void SourceVocabulary::observe_caller(const SourcePassageQuery& query, std::string_view text,
                                      std::string_view path, int first_line, const SourcePassageMatch& match,
                                      const std::optional<Target>& nominated) {
    if (source_native_path(path)) return;
    // A fragment's strongest lexical header may be a different declaration.
    // Require the complete spoken name, its published line and an actual
    // definition in this already opened, masked fragment.
    if (nominated && !nominated->behavioral && nominated->path == path && nominated->line >= first_line &&
        text.find(nominated->name) != text.npos && query.spells_caller(nominated->name)) {
        const auto exact = std::popcount(query.terms(nominated->name).exact);
        const auto header = query.reference(text, nominated->name, 6, false, {}).header;
        if (exact >= 3 && static_cast<std::size_t>(2 * exact + 1) >= query.concepts().size() && header &&
            first_line + std::count(text.begin(), text.begin() + *header, '\n') == nominated->line)
            remember(path, nominated->line, nominated->name, static_cast<unsigned>(2 * exact), true);
    }
    if (!match.header || match.matched_words < 3 || match.matched_words * 2 < query.concepts().size()) return;
    const auto code = source_code_only(text);
    const auto offset = *match.header;
    auto header = std::string_view(code).substr(offset);
    header = header.substr(0, header.find('\n'));
    // The actual name and declaration line must also match the graph
    // owner. A call on a neighboring line never identifies its owner.
    static const re2::RE2 owner(R"(\b([A-Za-z_$][\w$]{3,79})[ \t]*(?:[=(<:]))");
    re2::StringPiece input(header), name;
    while (re2::RE2::FindAndConsume(&input, owner, &name)) {
        const auto terms = query.terms(name);
        const int exact = std::popcount(terms.exact);
        if (exact < 3) continue;
        const auto line = first_line + static_cast<int>(std::count(code.begin(), code.begin() + offset, '\n'));
        remember(path, line, name, static_cast<unsigned>(exact + std::popcount(terms.groups)), true);
    }
}

std::optional<SourceVocabulary::Target> SourceVocabulary::target(const SourcePreference& preference) const {
    if (!has_site() || !preference.graph) return {};
    if (!entries.empty() && (entries.front().strength > site.strength ||
        (entries.front().strength == site.strength && entries.front().name != site.name))) return {};
    if (site.caller && preference.owner_index && preference.passages &&
        preference.owner_index->has_competing_declaration(*preference.passages, site.name, site.path, site.line)) return {};
    const auto& graph = preference.graph();
    if (site.caller && !graph.unique_call_owner(site.name, site.path, site.line)) return {};
    const auto it = graph.outgoing.find(site.path);
    if (it == graph.outgoing.end() || it->second.size() > 512) return {};
    std::optional<Target> found;
    for (const auto index : it->second) {
        const auto& link = graph.links[index];
        if (link.kind != "source-call" && link.kind != "source-construct") continue;
        if (site.caller) {
            if (link.source_start_line != site.line || link.source_symbol != site.name) continue;
        } else if (link.line != site.line) continue;
        // A different call on the same line is not the asserted subject.
        if (!site.caller && (site.imported.empty() ? site.name : site.imported) != link.target) continue;
        if (link.status != "resolved" || link.target_range_origin != "syntax-declaration" ||
            link.target_start_line < 1 || link.target_end_line < link.target_start_line ||
            !source_implementation_candidate(link.resolved_path) || link.target.empty() || link.target.size() > 80)
            return {};
        Target candidate{link.resolved_path, link.target, link.target_start_line, 0, link.target_end_line};
        if (found && *found != candidate) return {};
        found = std::move(candidate);
    }
    return found;
}

void SourceVocabulary::offer(std::string_view name, unsigned strength, bool documented, std::string_view setup) {
    if (!strength || name.size() < 5 || name.size() > 80) return;
    // Only compound identifiers, field names and diagnostic codes. Each
    // capture is an ASCII token, never a user-provided FTS expression.
    static const re2::RE2 compound(R"([a-z][A-Z]|[a-zA-Z0-9][_\-][a-zA-Z])");
    static const re2::RE2 token(R"([A-Za-z][A-Za-z0-9]*(?:[_-][A-Za-z0-9]+)*)");
    if (!re2::RE2::FullMatch(name, token) || !re2::RE2::PartialMatch(name, compound) ||
        std::count_if(name.begin(), name.end(), [](char ch) { return ch == '-' || ch == '_'; }) > 5) return;
    auto prior = std::find_if(entries.begin(), entries.end(), [&](const auto& clue) { return clue.name == name; });
    if (prior != entries.end()) {
        if (strength > prior->strength) prior->setup = setup;
        else if (strength == prior->strength && prior->setup != setup) prior->setup.clear();
        prior->strength = std::max(prior->strength, strength);
        prior->documented |= documented;
    } else entries.push_back({std::string(name), strength, documented, std::string(setup)});
    std::stable_sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.strength > b.strength;
    });
    if (entries.size() > max_clues) entries.pop_back();
}

void SourceVocabulary::observe_document(const SourcePassageQuery& query, std::string_view text) {
    if (text.find('`') == text.npos) return;
    static const re2::RE2 span(R"(`([a-zA-Z][a-zA-Z0-9_-]{4,79})(?:\(\))?`)");
    static const re2::RE2 code(R"(`[^`\n]*`)");
    // Join soft wraps, never separate paragraphs, list items or examples.
    std::string sentence;
    const auto submit = [&] {
        if (sentence.size() <= 384 && sentence.find('`') != sentence.npos) {
            re2::StringPiece rest(sentence), name, other;
            if (re2::RE2::FindAndConsume(&rest, span, &name) &&
                !re2::RE2::FindAndConsume(&rest, span, &other)) {
                std::string prose(sentence);
                re2::RE2::GlobalReplace(&prose, code, " ");
                offer(name, support(query, prose).strength, true);
            }
        }
        sentence.clear();
    };
    bool fenced = false;
    for (std::size_t pos = 0; pos < text.size();) {
        const auto eol = text.find('\n', pos);
        auto line = text.substr(pos, eol - pos);
        pos = eol == text.npos ? text.size() : eol + 1;
        const auto first = line.find_first_not_of(" \t\r");
        if (first == line.npos) { submit(); continue; }
        line.remove_prefix(first);
        if (line.starts_with("```") || line.starts_with("~~~")) {
            submit();
            fenced = !fenced;
            continue;
        }
        if (fenced) continue;
        // Keep table rows, headings and block quotes separate.
        if (line.starts_with('|')) {
            submit();
            // A single name cell paired with a description. Multiple data
            // columns may describe different owners or historical states.
            static const re2::RE2 pair(R"rx(^\|\s*`[A-Za-z][\w-]*(?:\(\))?`\s*\|[^|`]+\|\s*$)rx");
            if (re2::RE2::FullMatch(line, pair)) {
                sentence.assign(line);
                submit();
            }
            continue;
        }
        if (line.starts_with('#')) { submit(); continue; }
        if (line.starts_with('>')) { submit(); continue; }
        if (line.starts_with("- ") || line.starts_with("* ")) submit();
        while (!line.empty()) {
            const auto end = line.find_first_of(".!?");
            if (!sentence.empty()) sentence.push_back(' ');
            sentence.append(line.substr(0, end));
            if (end == line.npos) break;
            submit();
            line.remove_prefix(end + 1);
        }
    }
    submit();
}

void SourceVocabulary::observe_tests(const SourcePassageQuery& query, std::string_view text,
                                     std::string_view path, int first_line) {
    std::string masked;
    auto rest = text;
    while (const auto found = next_test_title(rest)) {
        const auto [call, title] = *found;
        if (title.size() < 8 || title.size() > 240) continue;
        const auto strength = query.has_constraint() ? query.constraint_support(title) : support(query, title).strength;
        if (!strength) continue;
        if (masked.empty()) masked = source_code_only(text);
        const auto pos = static_cast<std::size_t>(call.data() - text.data());
        if (std::string_view(masked).substr(pos, call.size()) != call) continue;
        const auto tail = std::string_view(masked).substr(text.size() - rest.size());
        const auto subject = test_subject(tail, TestWindow::fragment);
        if (subject.name.empty()) continue;
        const auto line = first_line + static_cast<int>(std::count(masked.c_str(), subject.name.data(), '\n'));
        // An explicit local alias cannot authorize a global spelling guess.
        // It needs a matching resolved call to the imported definition.
        static const re2::RE2 imports(R"(\bimport\s*\{([^{};]*)\}\s*from\b)");
        static const re2::RE2 alias(R"(\b([A-Za-z_$][\w$]*)\s+as\s+([A-Za-z_$][\w$]*)\b)");
        re2::StringPiece statements(masked), names, declared, alias_name;
        std::string_view imported;
        bool conflict = false;
        while (re2::RE2::FindAndConsume(&statements, imports, &names)) {
            while (re2::RE2::FindAndConsume(&names, alias, &declared, &alias_name)) {
                if (alias_name != subject.name) continue;
                conflict |= !imported.empty() && imported != declared;
                imported = declared;
            }
        }
        if (conflict) continue;
        if (imported.empty()) offer(subject.name, strength, false, subject.setup);
        if (!query.has_constraint()) remember(path, line, subject.name, strength, false, imported);
    }

    // In a native test a diagnostic can describe a directly asserted call.
    // Demand the actual assertion in masked code and a simple first argument.
    if (!query.has_constraint() && source_native_path(path) && text.find('"') != text.npos) {
        static const re2::RE2 check(
            R"rx(\b((?:expect|require|assert|CHECK_MESSAGE)\s*\(\s*!?\s*([a-zA-Z_]\w{4,79})\s*\()[^();{}]{0,180}\)\s*,\s*"([^"\n]{8,240})"\s*\))rx");
        re2::StringPiece assertions(text), head, name, message;
        while (re2::RE2::FindAndConsume(&assertions, check, &head, &name, &message)) {
            if (masked.empty()) masked = source_code_only(text);
            const auto at = static_cast<std::size_t>(head.data() - text.data());
            if (std::string_view(masked).substr(at, head.size()) != head) continue;
            offer(name, support(query, message).strength, false);
        }
    }

    // In Python the function name itself often provides the description.
    // Use only direct assertions inside this test at its own indentation.
    if (query.has_constraint() || text.find("def test_") == text.npos) return;
    if (masked.empty()) masked = source_code_only(text);
    // The common string mask handles single lines. Remove Python multiline
    // examples before interpreting an indented assertion as executable code.
    static const re2::RE2 triple(R"rx((?s)(""".*?(?:"""|$)|\x27{3}.*?(?:\x27{3}|$)))rx");
    re2::StringPiece raw(text), sample;
    while (re2::RE2::FindAndConsume(&raw, triple, &sample)) {
        const auto start = static_cast<std::size_t>(sample.data() - text.data());
        for (auto i = start; i < start + sample.size(); ++i)
            if (masked[i] != '\n') masked[i] = ' ';
    }
    static const re2::RE2 function(
        R"((?m)^([ \t]*)(?:async\s+)?def\s+test_(\w{8,180})\s*\([^()\n]*\)[ \t]*(?:->[^:\n]+)?[ \t]*:\s*\n)");
    static const re2::RE2 asserted(R"(^assert\s+(?:await\s+)?([A-Za-z_]\w{4,79})\s*\()");
    rest = masked;
    re2::StringPiece indent, description;
    while (re2::RE2::FindAndConsume(&rest, function, &indent, &description)) {
        const auto strength = support(query, description).strength;
        if (!strength) continue;
        std::string_view block = rest.substr(0, 640);
        std::string_view choice;
        std::size_t body_indent = 0;
        while (!block.empty()) {
            const auto end = block.find('\n');
            const auto line = block.substr(0, end);
            block.remove_prefix(end == block.npos ? block.size() : end + 1);
            const auto first = line.find_first_not_of(" \t\r");
            if (first == line.npos) continue;
            if (first <= indent.size()) break;
            if (!body_indent) body_indent = first;
            re2::StringPiece value;
            if (first == body_indent && re2::RE2::PartialMatch(line.substr(first), asserted, &value)) {
                if (!choice.empty() && choice != value) { choice = {}; break; }
                choice = value;
            }
        }
        if (!choice.empty()) {
            const auto line = first_line + static_cast<int>(std::count(masked.c_str(), choice.data(), '\n'));
            remember(path, line, choice, strength, false);
            offer(choice, strength, false);
        }
    }
}

bool SourceVocabulary::observe(const SourcePassageQuery& query, std::string_view text, Origin origin,
                               std::string_view path, int first_line) {
    if (origin == Origin::documentation) {
        observe_document(query, text);
        return false;
    }
    // Read arguments from masked source. The title supplies vocabulary
    // only when the corresponding call is actually present in code.
    if (origin == Origin::test) observe_tests(query, text, path, first_line);
    if (query.has_constraint()) return false;
    static const re2::RE2 comments(R"((?m)^[ \t]*(?://|#)[ \t]+([^\n]{8,240})\n)");
    static const re2::RE2 call(R"(\b([a-zA-Z][a-zA-Z0-9_]{4,79})[ \t]*\()");
    bool relevant_comment = false;
    re2::StringPiece rest(text), comment;
    while (re2::RE2::FindAndConsume(&rest, comments, &comment)) {
        const auto [strength, has_terms] = support(query, comment);
        relevant_comment |= has_terms;
        if (!strength) continue;
        auto block = rest.substr(0, 320);
        const auto boundary = block.find_first_of("\n}");
        const auto code = source_code_only(block.substr(0, boundary));
        re2::StringPiece input(code), name;
        std::string_view choice;
        while (re2::RE2::FindAndConsume(&input, call, &name)) {
            if (name.find('_') == name.npos && name.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == name.npos) continue;
            if (!choice.empty() && name != choice) { choice = {}; break; }
            choice = name;
        }
        if (!choice.empty()) offer(choice, strength, false);
    }
    return relevant_comment;
}

std::string SourceVocabulary::expression(bool file_vocabulary) const {
    std::string result;
    for (const auto& entry : entries) {
        if (!result.empty()) result += " OR ";
        result += "(\"";
        // A routed file stores a sorted set of words. Only actual fragments
        // have the original word order, and still require an exact byte match.
        for (const auto ch : entry.name) {
            if (file_vocabulary && (ch == '_' || ch == '-')) result += "\" AND \"";
            else result += ch;
        }
        result += "\")";
    }
    return result;
}

std::string SourceVocabulary::declaration_expression() const {
    // A popular name may appear in hundreds of imports or calls. Ask the
    // positional index for a declaration prefix before opening any body.
    // The binding must still pass the case-sensitive masked source check.
    std::string result;
    for (const auto& entry : entries) {
        // Keep every tied clue. A weak name with many uses must not crowd
        // an independently stronger label out of the verification window.
        if (entry.strength != entries.front().strength) break;
        for (const auto* word : {"function", "const", "class", "struct", "enum", "def", "fn", "func", "void"}) {
            if (!result.empty()) result += " OR ";
            result += '"';
            result += word;
            result += "\" + \"" + entry.name + '"';
        }
    }
    return result;
}

} // namespace shin::context
