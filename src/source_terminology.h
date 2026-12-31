#pragma once

#include "source_vocabulary.h"
#include "source_behavior.h"
#include "native_body.h"
#include <map>
#include <span>
#include <unordered_map>

struct sqlite3;

namespace shin::context {
struct RuntimeOptions;
struct SourceGraph;

// An inverted vocabulary for this immutable publication. Paths borrow the
// reader's admitted source map. No file bodies or user queries
// are retained, and the entries are never authority for a read.
class SourceTerminology {
public:
    void build(sqlite3* db, const RuntimeOptions& options,
               const std::map<std::string, std::string>& sources);
    std::optional<SourceVocabulary::Target> select(const SourcePassageQuery& query) const;
    std::optional<SourceVocabulary::Target> short_name(const SourcePassageQuery& query) const;
    struct NameHints {
        std::optional<SourceVocabulary::Target> compound;
        struct Owner { std::size_t file; std::string_view name; int line; };
        std::vector<Owner> owners;
    };
    NameHints name_hints(const SourcePassageQuery& query, std::span<const std::string> files = {}) const;
    std::optional<SourceVocabulary::Target> exact_declaration(sqlite3* db, std::string_view subject) const;
    struct Opening {
        const std::string* path;
        int first, last;
        std::string hash;
    };
    const Opening* method_opening(std::string_view qualified) const;
    // Bounded file hints only. A native prototype and its definition can
    // have the same spelling, so verify the body before emitting a window.
    std::vector<SourceVocabulary::Target> native_candidates(sqlite3* db, std::string_view subject,
                                                           std::string_view file) const;
    // A zero last line is a declaration start only. It carries no evidence
    // about the body or the extent of the declaration.
    struct Range { std::string_view name; int first, last; BehaviorMask traits = 0; };
    std::vector<Range> overlapping(std::string_view path, int first, int last, bool include_starts) const;
    struct Declaration {
        std::string symbol_name, span_hash;
        int start_line, end_line;
    };
    // Exact syntax records. No names, descriptions or source contents are
    // added to the search postings by this lookup.
    std::vector<Declaration> declarations(const RuntimeOptions& options, std::string_view path,
                                          int first, int last, std::size_t& remaining) const;
    // Disjoint from declaration lookups, names, postings and call binding.
    bool has_native_bodies() const { return !body_files.empty(); }
    std::optional<std::vector<NativeBody>> native_bodies(const RuntimeOptions& options,
        std::string_view path, std::size_t& remaining) const;
    bool has_competing_declaration(const SourcePassageQuery& query, std::string_view name,
                                   std::string_view path, int line) const;
    std::optional<SourceVocabulary::Target> spoken_declaration(
        sqlite3* db, std::string_view phrase, const SourceGraph& graph) const;
private:
    const std::vector<unsigned>* selective_names(const SourcePassageQuery& parser, std::string_view subject) const;
    struct Name {
        const std::string* path;
        std::string spelling;
        int line;
        std::uint8_t words;
        bool has_body;
    };
    struct Behavior { BehaviorMask traits, name_roles; unsigned id; int end_line; };
    std::vector<Behavior> behaviors;
    std::unordered_map<unsigned, std::string> callers;
    std::optional<SourceVocabulary::Target> behavior_target(const SourcePassageQuery& query) const;
    std::vector<Name> names;
    struct File { const std::string* path; unsigned ordinal, first; };
    struct Position { int line; unsigned offset; };
    std::vector<File> files;
    std::vector<Position> positions;
    struct BodyFile { const std::string* path; unsigned ordinal, offset, count; };
    std::vector<BodyFile> body_files;
    std::map<std::string, Opening, std::less<>> openings;
    bool ordered_names = true;
    std::unordered_map<std::string, std::vector<unsigned>> postings;
};
} // namespace shin::context
