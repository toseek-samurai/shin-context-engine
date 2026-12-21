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

    auto priority() const {
        return std::tuple{exact && declaration, std::popcount(operations), exact, std::popcount(topics), declaration};
    }
};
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

void OperationWindows::refine_guide(Json& row, std::string_view masked, const SourceRedaction& redaction) {
    if (labels.size() < 2 || masked.size() > remaining ||
        !source_documentation_path(row.at("path").get_ref<const std::string&>()) ||
        row.at("range_origin") != "bounded-text-fallback" ||
        redaction.intersects(row.at("byte_start"), row.at("byte_end"))) return;
    remaining -= masked.size();
    std::optional<std::size_t> match;
    for (std::size_t begin = 0; begin < masked.size();) {
        const auto newline = masked.find('\n', begin);
        const auto end = newline == masked.npos ? masked.size() : newline + 1;
        const auto line = masked.substr(begin, end - begin);
        if (line.size() <= 1024 && line.find('`') != line.npos && !redaction.intersects(begin, end) &&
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
                                             const SourceRedaction& redaction, const Json* selected) {
    if (!words || masked.size() > remaining || masked.size() > 24 * 1024 ||
        !source_program_path(path) || !source_implementation_candidate(path) ||
        path.starts_with("e2e/") || path.find("/e2e/") != path.npos) return {};
    const auto name = std::string_view(path).substr(path.rfind('/') + 1);
    const auto subject = words->word_bits(name.substr(0, name.rfind('.')));
    if (!subject) return {};
    remaining -= masked.size();
    const auto code = source_code_only(masked);
    static const re2::RE2 call(R"((?:^|[^\w$@])([a-zA-Z_$][\w$]{1,96})[ \t]*\()");
    static const re2::RE2 declaration(R"(^\s*(?:(?:export|async|static|public|protected|private)\s+)*(?:function|def|fun|fn|func|[A-Z][\w<>.]*|void|bool|int)\s+[\w$]+\s*\()");
    struct Line {
        std::size_t begin, end;
        std::uint64_t calls, terms;
        bool header = false, exact = false;
    };
    std::vector<Line> lines;
    std::uint64_t current = 0;
    for (std::size_t start = 0; start < code.size() && lines.size() < 640;) {
        const auto newline = code.find('\n', start);
        const auto end = newline == code.npos ? code.size() : newline + 1;
        auto text = std::string_view(code).substr(start, end - start);
        Line line{start, end, 0, 0};
        if (text.size() <= 720 && !redaction.intersects(start, end)) {
            line.terms = words->word_bits(text);
            if (line.terms) {
                line.header = re2::RE2::PartialMatch(text, declaration);
                std::string_view callee;
                while (re2::RE2::FindAndConsume(&text, call, &callee)) {
                    const auto terms = words->word_bits(callee);
                    line.calls |= terms;
                    if ((terms & ~subject) && callee.find_first_of("_$ABCDEFGHIJKLMNOPQRSTUVWXYZ") == callee.npos) {
                        line.exact = true;
                        if (selected && start >= selected->at("byte_start") && end <= selected->at("byte_end"))
                            current |= terms;
                    }
                }
            }
        }
        lines.push_back(line);
        start = end;
    }
    std::vector<Window> choices;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].calls || (!lines[i].header && !(lines[i].calls & ~subject))) continue;
        // A lone modifier of a longer call name is weak evidence. A file
        // name elsewhere in the window cannot bind it to this operation.
        if (!lines[i].exact && !lines[i].header && !(lines[i].terms & subject)) continue;
        Window candidate{i, i, 0, 0, lines[i].header, lines[i].exact};
        const auto indent = code.find_first_not_of(" \t", lines[i].begin) - lines[i].begin;
        for (auto j = i; j < lines.size() && j < i + 20; ++j) {
            if (lines[j].end - lines[i].begin > 720 || redaction.intersects(lines[j].begin, lines[j].end)) break;
            if (j > i && lines[j].header) break;
            candidate.last = j;
            candidate.operations |= lines[j].calls & ~subject;
            candidate.topics |= lines[j].terms;
            if (candidate.declaration && lines[j].end > lines[j].begin + indent &&
                code[lines[j].begin + indent] == '}' && code.find_first_not_of(" \t", lines[j].begin) == lines[j].begin + indent &&
                std::string_view(code).substr(lines[j].begin + indent + 1, lines[j].end - lines[j].begin - indent - 1)
                    .find_first_not_of(" \t\r\n;") == std::string_view::npos)
                break;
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
    const auto excerpt = [&](const Window& item) {
        const auto begin = lines[item.first].begin, end = lines[item.last].end;
        return Json{{"start_line", item.first + 1}, {"end_line", item.last + 1},
                    {"byte_start", begin}, {"byte_end", end}, {"span_hash", fnv1a64(masked.substr(begin, end - begin))},
                    {"range_origin", "operation-window"}};
    };
    const auto& best = choices.front();
    ImplementationDetails result{excerpt(best), {}};
    if (selected && best.declaration) for (const auto& other : choices) {
        if (!other.declaration || !other.exact) continue;
        if ((other.last < best.first || other.first > best.last) && (other.operations & ~best.operations)) {
            result.companion = excerpt(other);
            break;
        }
    }
    return result;
}
} // namespace shin::context
