#pragma once

#include "source_relations.h"

namespace shin::context {

class ScannedSourceDirectory;

// Project configuration is taken from the same observed bytes
// as the rest of the index. Never read a path supplied by a configuration.
std::vector<std::string> relative_script_modules(const ScannedSourceDirectory& files,
                                                 const std::string& path, const std::string& module);
bool module_configuration(std::string_view path);
// These entries can change the interpretation of uses in other files.
inline bool script_dispatch_metadata(const ScriptUse& use) {
    return use.kind == "extends" || use.kind == "factory" || use.kind == "block-static" ||
           use.kind == "block-instance" || use.kind == "block-own";
}
void bind_script_modules(const std::vector<std::string>& paths, const std::set<std::string>& indexed,
                         const std::vector<std::string>& configurations,
                         std::vector<SourceRelationInputs>& inputs, const std::set<std::string>& partial,
                         std::span<const unsigned char> retained = {});

} // namespace shin::context
