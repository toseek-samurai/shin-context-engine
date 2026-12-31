#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace shin::context {
class SourcePassageQuery;
std::string size_guard_operand(std::string_view text);
bool family_call_site(std::string_view text, std::string_view prefix, std::string_view verb);

// Evidence for ranking only. Both operands and context refer to the original
// query vocabulary. They cannot bind a symbol or establish an edge.
struct ActionEvidence {
    std::uint64_t terms = 0, choices = 0, fields = 0, operands = 0;
    void include(const ActionEvidence& line) {
        terms |= line.terms;
        choices |= line.choices;
        fields |= line.fields;
        operands |= line.operands;
    }
};

class SourceActions {
public:
    using Scores = std::array<int, 2>;
    bool active() const { return select || write; }
    bool selects() const { return select != 0; }
    bool scoped() const { return active() && !type.empty(); }
    bool accepts(std::string_view name) const { return !scoped() || name == type; }
    const std::string& method() const { return member; }
    const std::string& field_expression() const { return lookup; }
    void prepare(const SourcePassageQuery& words, std::string_view question);
    ActionEvidence inspect(const SourcePassageQuery& words, std::string_view text,
                           std::string_view code, std::uint64_t terms) const;
    Scores score(const ActionEvidence& evidence, std::uint64_t owner) const;
    Scores passage(const SourcePassageQuery& words, std::string_view path, std::string_view text) const;
private:
    std::uint64_t select = 0, write = 0;
    std::string lookup, type, member;
    std::vector<std::pair<std::string, std::uint64_t>> compounds;
};
} // namespace shin::context
