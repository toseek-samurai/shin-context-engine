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
        const auto removed = client_config::remove_server(rebound, fixture.client);
        if (!client_config::read_server(removed, fixture.client).is_null() ||
            removed.find(new_command) != std::string::npos)
            throw std::runtime_error(std::string(fixture.client) + " retained the Shin entry");
    }
    struct Removal {
        const char* client;
        const char* source, *unchanged;
    };
    constexpr std::array removal_fixtures{
        Removal{"codex", "model = \"модель\"\n[mcp_servers.shin]\ncommand = \"/native/shin-mcp\"\n"
                         "[mcp_servers.shin.env]\nSHIN_MODE = \"local\"\n# outside\n[mcp_servers.peer]\ncommand = \"peer\"\n",
                "model = \"модель\"\n# outside\n[mcp_servers.peer]\ncommand = \"peer\"\n"},
        Removal{"codex", "mcp_servers = { shin = { command = \"/native/shin-mcp\" }, peer = {command = \"peer\"} }\n",
                "peer = {command = \"peer\"} }\n"},
        Removal{"opencode", R"({"mcp":{"peer":{"command":["peer"]}, /* outside */ "shin":{"command":["/native/shin-mcp"]},}})",
                R"("peer":{"command":["peer"]}, /* outside */ )"},
        Removal{"claude", R"({"mcpServers":{"peer":{"command":"peer"},"shin":{"command":"/native/shin-mcp"}}})",
                R"({"mcpServers":{"peer":{"command":"peer"}}})"},
        Removal{"hermes", "mcp_servers:\n  shin:\n    command: /native/shin-mcp\n  # outside\n  peer:\n    command: peer\n",
                "mcp_servers:\n  # outside\n  peer:\n    command: peer\n"},
        Removal{"hermes", "mcp_servers: {peer: {command: peer}, shin: {command: /native/shin-mcp}}\n",
                "mcp_servers: {peer: {command: peer} }\n"},
    };
    for (const auto& fixture : removal_fixtures) {
        const auto removed = client_config::remove_server(fixture.source, fixture.client);
        if (!client_config::read_server(removed, fixture.client).is_null() ||
            removed.find(fixture.unchanged) == std::string::npos)
            throw std::runtime_error(std::string(fixture.client) + " changed unrelated settings: " + removed);
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
