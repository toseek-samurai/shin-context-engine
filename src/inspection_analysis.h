#pragma once

#include "context_types.h"

namespace shin::context {

// Shared by the CLI, MCP and the service. The default inventory has no options.
void validate_inspection(const Json& analysis, const std::string& symbol);
void inspection_option(Json& analysis, std::string_view option, std::string_view value);
Json inspect_analysis(const RuntimeOptions& options, const Json& manifest, const std::string& snapshot,
                      const std::string& path, const std::string& symbol, const std::string& cursor,
                      const Json& analysis);

} // namespace shin::context
