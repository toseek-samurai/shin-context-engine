#pragma once

#include "source_relations.h"

namespace shin::context {

// Project configuration is taken from the same observed bytes
// as the rest of the index. Never read a path supplied by a configuration.
std::vector<std::string> relative_script_modules(const std::map<std::string, const Json*>& files,
                                                 const std::string& path, const std::string& module);
bool module_configuration(std::string_view path);
void bind_script_modules(const std::vector<std::string>& paths, const std::set<std::string>& indexed,
                         const std::vector<std::string>& configurations,
                         std::vector<SourceRelationInputs>& inputs, const std::set<std::string>& partial);

} // namespace shin::context
