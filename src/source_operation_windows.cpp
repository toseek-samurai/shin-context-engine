#include "source_implementation.h"
#include "context_internal.h"
#include "source_evidence.h"
#include "source_passage.h"
#include "source_query_terms.h"
#include "source_read.h"

#include <algorithm>
#include <bit>
#include <re2/re2.h>
#include <tuple>

namespace shin::context {
namespace {
struct Window {
    std::size_t first, last;
    std::uint64_t operations, topics;
    bool declaration, exact;
    int evidence = 0;
    std::uint64_t fields = 0, choices = 0;

    auto priority() const {
        return std::tuple{evidence > 0, evidence && declaration, evidence, exact && declaration,
                          std::popcount(operations), exact, std::popcount(topics), declaration};
    }
};
}

// A compound key is useful when the operation actually writes a matching
// value. Recover only that literal, with its receiver, assignment and value
// still visible after masking prose. Reads and comparisons do not qualify.
std::uint64_t requested_field_write(const SourcePassageQuery& words, std::uint64_t subject,
                                    std::string_view line, std::string_view code) {
    static const re2::RE2 store(
        R"rx(([\w$]+)[ \t]*\[[ \t]*(?:"([\w$.-]{3,95})"|'([\w$.-]{3,95})')[ \t]*\][ \t]*(=)[ \t]*([a-zA-Z_$][\w$]{0,95})[ \t]*;?[ \t]*\r?\n?$)rx");
    std::string_view receiver, key, alternate, op, value;
    if (!re2::RE2::PartialMatch(line, store, &receiver, &key, &alternate, &op, &value)) return 0;
    const auto visible = [&](std::string_view part) {
        return code.substr(static_cast<std::size_t>(part.data() - line.data()), part.size()) == part;
    };
    if (!visible(receiver) || !visible(op) || !visible(value)) return 0;
    const auto terms = words.word_bits(key.empty() ? alternate : key) & ~subject;
    return std::popcount(terms) >= 2 && (terms & words.word_bits(value)) ? terms : 0;
}

// A registry row that lists multiple identifiers from the code can
// summarize a whole family of operations. Keep this corroboration local
// to the verified excerpts and never infer a link or an execution result.
void OperationWindows::observe(std::string_view excerpt) {
    static const re2::RE2 label(R"rx(["']([a-zA-Z_$][\w$.-]{2,95})["'])rx");
    std::string_view name;
    while (labels.size() < 12 && re2::RE2::FindAndConsume(&excerpt, label, &name))
        if (std::popcount(words->word_bits(name)) >= 2) append_unique_string(labels, std::string(name));
}

void OperationWindows::refine_guide(Json& row, std::string_view masked) {
    if (labels.size() < 2 || masked.size() > remaining ||
        !source_documentation_path(row.at("path").get_ref<const std::string&>()) ||
        row.at("range_origin") != "bounded-text-fallback") return;
    remaining -= masked.size();
    std::optional<std::size_t> match;
    for (std::size_t begin = 0; begin < masked.size();) {
        const auto newline = masked.find('\n', begin);
        const auto end = newline == masked.npos ? masked.size() : newline + 1;
        const auto line = masked.substr(begin, end - begin);
        if (line.size() <= 1024 && line.find('`') != line.npos &&
            std::count_if(labels.begin(), labels.end(), [&](const auto& label) {
                return line.find("`" + label + "`") != line.npos;
            }) >= 2) {
            if (match) return;
            match = begin;
        }
        begin = end;
    }
    if (!match) return;
    const auto newline = masked.find('\n', *match);
    const auto end = newline == masked.npos ? masked.size() : newline + 1;
    const auto number = 1 + std::count(masked.begin(), masked.begin() + *match, '\n');
    row.update({{"start_line", number}, {"end_line", number}, {"byte_start", *match}, {"byte_end", end},
                {"span_hash", fnv1a64(masked.substr(*match, end - *match))}, {"range_origin", "documented-key"}});
}

// Long descriptions often find an import block or an adjacent method
// through the same type name. Compare actual calls and declarations in
// complete lines. Repeated uses of one stem still contribute just once.
ImplementationDetails OperationWindows::find(const std::string& path, std::string_view masked,
                                             const Json* selected) {
    if (!words || masked.size() > remaining || masked.size() > 24 * 1024 ||
        !source_program_path(path) || !source_implementation_candidate(path) ||
        path.starts_with("e2e/") || path.find("/e2e/") != path.npos) return {};
    const auto name = std::string_view(path).substr(path.rfind('/') + 1);
    if (actions && !actions->accepts(name.substr(0, name.rfind('.')))) return {};
    const auto subject = words->word_bits(name.substr(0, name.rfind('.')));
    if (!subject && !actions) return {};
    remaining -= masked.size();
    const auto code = source_code_only(masked);
    static const re2::RE2 call(R"((?:^|[^\w$@])([a-zA-Z_$][\w$]{1,96})[ \t]*\()");
    static const re2::RE2 declaration(R"(^\s*(?:(?:export|async|static|public|protected|private|internal|override)\s+)*(?:function|def|fun|fn|func|[A-Z][\w<>.]*|void|bool|int)\s+([\w$]+)\s*\()");
    struct Line {
        std::size_t begin, end;
        std::uint64_t calls, terms;
        bool header = false, exact = false;
        ActionEvidence action{};
    };
    std::vector<Line> lines;
    std::uint64_t current = 0;
    std::optional<std::size_t> method;
    std::optional<Window> field;
    for (std::size_t start = 0; start < code.size() && lines.size() < 640;) {
        const auto newline = code.find('\n', start);
        const auto end = newline == code.npos ? code.size() : newline + 1;
        auto text = std::string_view(code).substr(start, end - start);
        Line line{start, end, 0, 0};
        if (text.size() <= max_bytes) {
            line.terms = words->word_bits(text);
            std::string_view declared;
            if ((actions || line.terms) && text.find('(') != text.npos)
                line.header = re2::RE2::PartialMatch(text, declaration, &declared);
            if (actions) {
                if (actions->scoped() && declared == actions->method()) {
                    if (method) return {};
                    method = lines.size();
                }
                line.action = actions->inspect(*words, masked.substr(start, end - start), text, line.terms);
            }
            if (line.terms) {
                // A verified write already answers part of the question.
                // Do not replace it with calls to similarly named methods.
                if (selected && text.find('[') != text.npos && start >= selected->at("byte_start") &&
                    end <= selected->at("byte_end") &&
                    requested_field_write(*words, subject, masked.substr(start, end - start), text)) {
                    if (!field) field = Window{lines.size(), lines.size(), 0, 0, false, false};
                    field->last = lines.size();
                }
                std::string_view callee;
                while (re2::RE2::FindAndConsume(&text, call, &callee)) {
                    const auto terms = words->word_bits(callee);
                    line.calls |= terms;
                    if (!(terms & ~subject)) continue;
                    const bool exact = callee.find_first_of("_$ABCDEFGHIJKLMNOPQRSTUVWXYZ") == callee.npos;
                    if (exact) line.exact = true;
                    // Preserve compound calls on the general operation route.
                    // A selection or write has its own stronger evidence.
                    const bool compound = !actions && !line.header && std::popcount(terms) >= 2;
                    if ((exact || compound) && selected && start >= selected->at("byte_start") &&
                        end <= selected->at("byte_end")) current |= terms;
                }
            }
        }
        lines.push_back(line);
        start = end;
    }
    const auto excerpt = [&](const Window& item) {
        const auto begin = lines[item.first].begin, end = lines[item.last].end;
        return Json{{"start_line", item.first + 1}, {"end_line", item.last + 1},
                    {"byte_start", begin}, {"byte_end", end}, {"span_hash", fnv1a64(masked.substr(begin, end - begin))},
                    {"range_origin", "operation-window"}};
    };
    if (actions && actions->scoped() && (!method || field || lines.back().end != code.size())) return {};
    if (field) {
        // Keep the write on the same delivery footing as a call. Fit its
        // inputs and surrounding checks inside the original lexical span.
        // Preserve the original if it also contains a requested call that
        // would be lost by narrowing it.
        const auto fits = [&](std::size_t first, std::size_t last) {
            return last - first < 20 && lines[last].end - lines[first].begin <= max_bytes &&
                   lines[first].begin >= selected->at("byte_start") && lines[last].end <= selected->at("byte_end");
        };
        if (!fits(field->first, field->last)) return {};
        while (field->first && fits(field->first - 1, field->last)) --field->first;
        while (field->last + 1 < lines.size() && fits(field->first, field->last + 1)) ++field->last;
        for (auto i = field->first; i <= field->last; ++i)
            if (lines[i].exact) field->operations |= lines[i].calls;
        if (current & ~field->operations) return {};
        return {excerpt(*field), {}};
    }
    std::vector<Window> choices;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (method && i != *method) continue;
        const bool anchored = actions && (lines[i].header || lines[i].action.choices || lines[i].action.fields);
        if (!anchored && (!lines[i].calls || (!lines[i].header && !(lines[i].calls & ~subject)))) continue;
        // A lone modifier of a longer call name is weak evidence. A file
        // name elsewhere in the window cannot bind it to this operation.
        if (!anchored && !lines[i].exact && !lines[i].header && !(lines[i].terms & subject)) continue;
        Window candidate{i, i, 0, 0, lines[i].header, lines[i].exact};
        ActionEvidence evidence;
        const auto indent = code.find_first_not_of(" \t", lines[i].begin) - lines[i].begin;
        for (auto j = i; j < lines.size() && j < i + 20; ++j) {
            if (lines[j].end - lines[i].begin > max_bytes) break;
            if (j > i && lines[j].header) break;
            candidate.last = j;
            candidate.operations |= lines[j].calls & ~subject;
            candidate.topics |= lines[j].terms;
            if (actions) evidence.include(lines[j].action);
            if (candidate.declaration && lines[j].end > lines[j].begin + indent &&
                code[lines[j].begin + indent] == '}' && code.find_first_not_of(" \t", lines[j].begin) == lines[j].begin + indent &&
                std::string_view(code).substr(lines[j].begin + indent + 1, lines[j].end - lines[j].begin - indent - 1)
                    .find_first_not_of(" \t\r\n;") == std::string_view::npos)
                break;
        }
        if (actions) {
            const auto scores = actions->score(evidence, subject);
            candidate.evidence = scores[0] + scores[1];
            if (candidate.evidence && !(current & ~candidate.operations)) {
                candidate.fields = evidence.fields;
                candidate.choices = evidence.choices;
                choices.push_back(candidate);
                continue;
            }
            if (method || !subject || !lines[i].calls) continue;
        }
        // Require corroboration beyond a single operation name and the
        // file name. Never replace a window that already covers the calls.
        if (std::popcount(candidate.topics) < 2 || std::popcount(candidate.topics | subject) < 3 ||
            (!(candidate.topics & subject) && !candidate.exact) || (current & ~candidate.operations)) continue;
        if (!candidate.exact && !candidate.declaration && std::popcount(candidate.topics & ~subject) < 2) continue;
        if (!(candidate.operations & ~current) && !(candidate.declaration && !current &&
            std::popcount(candidate.topics) >= 3 && (candidate.topics & ~subject))) continue;
        choices.push_back(candidate);
    }
    if (choices.empty()) return {};
    std::stable_sort(choices.begin(), choices.end(), [](const auto& a, const auto& b) {
        return a.priority() > b.priority();
    });
    const auto& best = choices.front();
    ImplementationDetails result{excerpt(best), {}};
    if (selected && best.declaration) for (const auto& other : choices) {
        if (!other.declaration || (!other.exact && !other.evidence)) continue;
        const bool complements = (other.fields & ~best.fields) || (other.choices & ~best.choices) ||
                                 (other.choices && (other.topics & ~best.topics));
        if ((other.last < best.first || other.first > best.last) &&
            (complements || (other.operations & ~best.operations))) {
            result.companion = excerpt(other);
            break;
        }
    }
    return result;
}
} // namespace shin::context
