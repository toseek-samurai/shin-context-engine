#pragma once
#include "shin/observer/io.h"

namespace shin::observer::client_config {
// Editors change only the selected Shin entry, retaining unrelated source bytes.
Json merge_server(const Json& before, const Json& desired, bool opencode);
// Only the selected Shin entry is returned; never expose unrelated settings.
Json read_server(const std::string& source, const std::string& client);
Json read_json_server(const std::string& source, const std::string& client);
void check_claude_project_override(const std::string& source, const std::string& root);
Json read_toml_server(const std::string& source);
Json read_yaml_server(const std::string& source);
std::string merge_json(const std::string& source, const Json& desired, const std::string& client);
std::string merge_toml(const std::string& source, const Json& desired);
std::string merge_yaml(const std::string& source, const Json& desired);
// Relocate only the existing executable. Preserve the reviewed argument list,
// enablement and every other setting, including comments in OpenCode arrays.
std::string rebind_command(const std::string& source, const std::string& client, const fs::path& executable);
std::string rebind_json_command(const std::string& source, const std::string& client, const std::string& command);
std::string rebind_toml_command(const std::string& source, const std::string& command);
std::string rebind_yaml_command(const std::string& source, const std::string& command);
// Erase the selected Shin entry after its ownership has been verified.
std::string remove_server(const std::string& source, const std::string& client);
std::string remove_json_server(const std::string& source, const std::string& client);
std::string remove_toml_server(const std::string& source);
std::string remove_yaml_server(const std::string& source);
}
