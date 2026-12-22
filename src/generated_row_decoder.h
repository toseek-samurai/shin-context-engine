#pragma once

#include "context_types.h"

namespace shin::context {

inline constexpr long long kMaxGeneratedIndexRowBytes = 64LL * 1024LL * 1024LL;

SectionRow decode_generated_section_row(std::string_view line);
SourceDoc decode_generated_document_row(std::string_view line);
LinkRow decode_generated_link_row(std::string_view line);
FactRow decode_generated_fact_row(std::string_view line);
FactRow decode_generated_decision_row(std::string_view line);
FactRow decode_generated_typed_reference_row(std::string_view line);


std::string generated_row_decoder_version();
std::string generated_row_decoder_implementation();

}  // namespace shin::context
