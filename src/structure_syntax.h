#pragma once

#include "source_syntax.h"
#include <tree_sitter/api.h>

namespace shin::context {

const TSLanguage* structure_grammar(std::string_view language) noexcept;
void inspect_structure_node(SyntaxFacts& facts, TSNode node, std::string_view content,
                            std::string_view path, bool contracts);
void inspect_structure_links(SyntaxFacts& facts, TSNode root, std::string_view content, std::string_view path);

}  // namespace shin::context
