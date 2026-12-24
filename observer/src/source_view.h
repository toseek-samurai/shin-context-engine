#pragma once
#include "shin/observer/observer.h"

namespace shin::observer {
// The structured receipt and the text describe the same bounded projection.
// Inspection has a JSON inventory instead of a text-body delivery receipt.
struct SourceViewProjection {
    std::string text;
    Json receipt;
};
// CLI envelopes own the native result. Local delivery already has it in
// memory and can lend it for the duration of this projection.
SourceViewProjection project_source_view(const Json& result, std::size_t maximum_bytes = 8192,
                                         const Json* native_source = nullptr);
} // namespace shin::observer
