#pragma once

#include "context_types.h"

namespace shin::context {

// Shared by the CLI, MCP and the service. The default inventory has no options.
void validate_inspection(const Json& analysis, const std::string& symbol);
void inspection_option(Json& analysis, std::string_view option, std::string_view value);
// Internal second leg of a comparison. The public inspection grammar never
// accepts caller-provided lookup keys or an unscoped file search.
Json contract_lookup_request(const Json& items, bool& truncated);
bool valid_contract_keys(const Json& keys);
bool valid_contract_lookup(const Json& analysis);
bool matching_contract_sites(const Json& a, const Json& b);
bool contract_source_path(std::string_view path, const Json& keys);
Json inspect_contract_candidates(const RuntimeOptions& options, const Json& manifest, const std::string& snapshot,
                                 const Json& analysis, const std::vector<std::string>& paths, bool truncated);
Json inspect_analysis(const RuntimeOptions& options, const Json& manifest, const std::string& snapshot,
                      const std::string& path, const std::string& symbol, const std::string& cursor,
                      const Json& analysis);

} // namespace shin::context
