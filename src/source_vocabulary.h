#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace shin::context {
struct SourcePreference;
class SourcePassageQuery;
struct SourcePassageMatch;

// Short-lived associations from the same snapshot as a single question.
// A clue is a retrieval hint, never a declaration or a graph edge.
class SourceVocabulary {
public:
    struct Clue {
        std::string name;
        unsigned strength;
        bool documented;
        std::string setup;
    };
    static constexpr std::size_t max_clues = 4;
    enum class Origin { documentation, test, implementation };
    // A supported source comment can also point to the local statement.
    // Report that fact to avoid another comment scan on unrelated fragments.
    bool observe(const SourcePassageQuery& query, std::string_view text, Origin origin,
                 std::string_view path = {}, int first_line = 0);
    struct Target {
        std::string path, name;
        int line;
        std::uint64_t behavioral = 0;
        int end_line = 0;
        bool compound_subject = false;
        bool operator==(const Target&) const = default;
    };
    void observe_caller(const SourcePassageQuery& query, std::string_view text,
                        std::string_view path, int first_line, const SourcePassageMatch& match,
                        const std::optional<Target>& nominated);
    std::optional<Target> target(const SourcePreference& preference) const;
    void observe_local(const SourcePassageQuery& query, const std::string& path, std::string_view text);
    std::optional<Target> local_target() const { return local_tie ? std::nullopt : local; }
    bool has_site() const { return !site.path.empty() && !tied; }
    const std::vector<Clue>& clues() const { return entries; }
    std::string expression(bool file_vocabulary) const;
    std::string declaration_expression() const;
private:
    void observe_document(const SourcePassageQuery& query, std::string_view text);
    void observe_tests(const SourcePassageQuery& query, std::string_view text, std::string_view path, int first_line);
    // A test identifies an invocation. A descriptive function identifies
    // an owner. Resolve only the strongest unambiguous site in this question.
    struct Site {
        std::string path, name;
        int line = 0;
        unsigned strength = 0;
        bool caller = false;
        std::string imported{};
    } site;
    bool tied = false;
    std::optional<Target> local;
    int local_strength = 0;
    bool local_tie = false;
    void remember(std::string_view path, int line, std::string_view name, unsigned strength, bool caller,
                  std::string_view imported = {});
    void offer(std::string_view name, unsigned strength, bool documented, std::string_view setup = {});
    std::vector<Clue> entries;
};

} // namespace shin::context
