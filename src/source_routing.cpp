#include "source_routing.h"
#include "context_internal.h"
#include "source_syntax.h"

namespace shin::context {
bool exceeds_eager_source_work(const SourceFactPathResult& paths) {
    // Opening every file a second time to build a cold reader costs work even
    // when the files are small. Use the vocabulary from the verified scan for
    // large fan-out; this switches representation, never file eligibility.
    constexpr std::size_t eager_file_opens = 8192;
    return paths.text_bytes > kSourceIndexBytes || paths.paths.size() > eager_file_opens;
}

bool needs_source_file_routing(const SourceFactPathResult& paths) {
    // Adjacent final chunks cannot fit in one 1 KiB window: the emitter merges
    // them whenever they can. Pairing neighbors gives a safe corpus-wide upper
    // bound even for tiny syntax nodes, with one unpaired row per file.
    return exceeds_eager_source_work(paths) || paths.paths.size() + paths.text_bytes / 512 >= kSourceIndexRows;
}

namespace {
// Append only compound identifiers, preserving source order, spelling and
// duplicates. A boundary requires an uppercase ASCII byte. Plain words pass
// through without building a token or rescanning their contents.
void append_compounds(std::string& row, std::string_view text, char separator) {
    const auto identifier_byte = [](unsigned char byte) { return is_ascii_alnum(byte) || byte == '_'; };
    for (std::size_t i = 1; i < text.size(); ++i) {
        if (!is_ascii_upper(text[i]) || !identifier_word_boundary(text, i)) continue;
        auto start = i - 1;
        while (start && identifier_byte(text[start - 1])) --start;
        row += separator;
        separator = ' ';
        row.append(text.substr(start, i - start));
        start = i++;
        while (i < text.size() && identifier_byte(text[i])) {
            if (is_ascii_upper(text[i]) && identifier_word_boundary(text, i)) {
                row += ' ';
                row.append(text.substr(start, i - start));
                start = i;
            }
            ++i;
        }
        row += ' ';
        row.append(text.substr(start, i - start));
    }
}
} // namespace

std::string source_search_projection(std::string_view text) {
    std::string row(text);
    append_compounds(row, text, '\n');
    return row;
}

SourceFragmentProjection::SourceFragmentProjection(std::string_view path) : row(path), prefix(path.size() + 1) {
    row += '\n';
    append_compounds(path_terms, path, '\n');
}

const std::string& SourceFragmentProjection::project(std::string_view masked) {
    row.resize(prefix);
    row.append(masked);
    row += path_terms;
    append_compounds(row, masked, path_terms.empty() ? '\n' : ' ');
    return row;
}

std::string source_routing_terms(const std::string& path, const std::string& content, const SyntaxChunking& plan) {
    if (content.empty()) return {};
    if (!plan.coverage_complete)
        throw_index_error("source-discovery-incomplete-source", "Source routing requires complete bounded source windows.");
    std::set<std::string> terms;
    const auto collect = [&](std::string_view text) {
        // ASCII punctuation/space separates unicode61 terms. Keep non-ASCII
        // bytes intact for the same native tokenizer and Porter stemmer.
        const auto token_byte = [](unsigned char c) { return c >= 0x80 || is_ascii_alnum(c); };
        for (std::size_t i = 0; i < text.size();) {
            if (!token_byte(static_cast<unsigned char>(text[i]))) { ++i; continue; }
            const auto start = i++;
            while (i < text.size() && token_byte(static_cast<unsigned char>(text[i]))) ++i;
            terms.emplace(text.substr(start, i - start));
        }
    };
    collect(source_search_projection(path));
    for (const auto& chunk : plan.chunks)
        collect(source_search_projection(std::string_view(content).substr(chunk.begin, chunk.end - chunk.begin)));
    std::string vocabulary;
    for (const auto& term : terms) {
        if (!vocabulary.empty()) vocabulary.push_back(' ');
        vocabulary += term;
    }
    return vocabulary;
}
} // namespace shin::context
