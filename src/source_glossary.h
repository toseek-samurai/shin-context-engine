#pragma once
#include "context_types.h"

namespace shin::context {
inline constexpr std::string_view kSourceGlossaryFile = "docs/kb/generated/source-glossary.tsv";
inline constexpr char kSourceGlossaryFormat[] = "source-glossary-v4";
inline constexpr std::size_t kGlossaryNames = 48000, kGlossaryBytes = 4 * 1024 * 1024;
inline constexpr std::size_t kDescriptionsPerFile = 16, kDescriptionBytes = 160;

// The incremental renderer must keep these declarations until the current
// document and graph evidence has been bound to them.
bool glossary_declaration(const FactRow& fact);
void collect_source_descriptions(SourceFactSource& source, std::string_view masked,
                                 const std::vector<FactRow>& declarations);
// Optional ranking evidence from the same scan as the verified fact store.
std::string source_glossary(const GeneratedRows& rows);
} // namespace shin::context
