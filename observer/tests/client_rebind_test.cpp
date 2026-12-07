#include "../src/client_config.h"
#include <array>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace shin::observer;

int main() try {
    struct Settings {
        const char* client;
        const char* source;
    };
    constexpr std::array fixtures{
        Settings{"codex", "model = \"fixture\"\n[mcp_servers.shin]\ncommand = \"/brew/shin-mcp\" # keep\nargs = [\"--home\", \"/data\"]\n"},
        Settings{"opencode", R"({"mcp":{"shin":{"type":"local","command":["/brew/shin-mcp", /* keep */ "--home", "/data"],"enabled":false}}})"},
        Settings{"hermes", "model: fixture\nmcp_servers:\n  shin:\n    command: \"/brew/shin-mcp\" # keep\n    args: [--home, /data]\n"},
        Settings{"claude", R"({"mcpServers":{"shin":{"type":"stdio","command":"/brew/shin-mcp","args":["--home","/data"]},"other":{"command":"/brew/shin-mcp"}}})"},
        Settings{"command-code", R"({"retained":true,"mcpServers":{"shin":{"command":"/brew/shin-mcp","args":["--home","/data"]}}})"},
    };
    for (const auto& fixture : fixtures) {
        std::string expected(fixture.source);
        const std::string old_command = "/brew/shin-mcp", new_command = "/native/shin-mcp";
        expected.replace(expected.find(old_command), old_command.size(), new_command);
        const auto rebound = client_config::rebind_command(fixture.source, fixture.client, fs::path(new_command));
        if (rebound != expected)
            throw std::runtime_error(std::string(fixture.client) + " changed bytes outside the Shin executable path");
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
