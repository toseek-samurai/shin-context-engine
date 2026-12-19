#pragma once

#include "context_types.h"

namespace shin::context::experiment {

// Conservative capacity estimate for one row's prepared fields. Text views
// borrow the row, whose storage is accounted for separately.
inline std::size_t fields_payload(const std::vector<FieldMatchInput>& fields) {
    std::size_t bytes = fields.capacity() * sizeof(FieldMatchInput);
    for (const auto& field : fields) {
        bytes += field.lexical_terms.capacity() * sizeof(std::string);
        for (const auto& term : field.lexical_terms) bytes += term.capacity() + 1;
        bytes += field.normalized_text.capacity() + 1;
        bytes += field.ascii_probe.capacity() + 1;
    }
    return bytes;
}

} // namespace shin::context::experiment
