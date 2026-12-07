#include "client_config.h"
#include <toml++/toml.hpp>
#include <sstream>

namespace shin::observer::client_config {
namespace {
std::size_t offset(const std::string& text, toml::source_position position) {
    unsigned line = 1, column = 1;
    std::size_t i = text.starts_with("\xef\xbb\xbf") ? 3 : 0;
    for (; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xc0) == 0x80) continue;
        if (line == position.line && column == position.column) return i;
        if (text[i] == '\n') { ++line; column = 1; }
        else ++column;
    }
    if (line == position.line && column == position.column) return i;
    throw Error("client-config-invalid", "Cannot locate a TOML setting safely.");
}
Json node_json(const toml::node& node) {
    std::ostringstream stream; stream << toml::json_formatter(node); return Json::parse(stream.str());
}
using Range = std::pair<std::size_t, std::size_t>;
Range line_range(const std::string& source, std::size_t begin, std::size_t end) {
    const auto previous = begin == 0 ? std::string::npos : source.rfind('\n', begin - 1);
    const auto next = source.find('\n', end);
    return {previous == std::string::npos ? 0 : previous + 1, next == std::string::npos ? source.size() : next + 1};
}
void table_ranges(const std::string& source, const toml::table& table, std::vector<Range>& ranges) {
    if (table.source().begin.line) {
        const auto begin = offset(source, table.source().begin);
        if (begin < source.size() && source[begin] == '[') ranges.push_back(line_range(source, begin, begin));
    }
    for (const auto& [key, value] : table) {
        if (const auto* nested = value.as_table(); nested && !nested->is_inline()) {
            table_ranges(source, *nested, ranges);
        } else if (const auto* array = value.as_array(); array && !array->empty() && array->is_array_of_tables() &&
                   !array->front().as_table()->is_inline()) {
            for (const auto& child : *array) table_ranges(source, *child.as_table(), ranges);
        } else {
            ranges.push_back(line_range(source, offset(source, key.source().begin), offset(source, value.source().end)));
        }
    }
}
}
Json read_toml_server(const std::string& source) {
    const auto parsed = toml::parse(source);
    const auto* container = parsed["mcp_servers"].as_table();
    if (parsed.contains("mcp_servers") && !container) throw Error("client-config-invalid", "mcp_servers must be a TOML table.");
    const auto* server = container ? container->get("shin") : nullptr;
    return server ? node_json(*server) : Json();
}
std::string remove_toml_server(const std::string& source) {
    auto expected = toml::parse(source);
    auto* container = expected["mcp_servers"].as_table();
    if (!container || !container->contains("shin")) return source;
    const auto entry = container->find("shin");
    const auto* server = entry->second.as_table();
    if (!server) throw Error("client-config-invalid", "The shin entry must be a TOML table.");
    auto result = source;
    if (container->is_inline()) {
        auto begin = offset(source, entry->first.source().begin);
        auto end = offset(source, server->source().end);
        const auto after = source.find_first_not_of(" \t\r\n", end);
        if (after != std::string::npos && source[after] == ',') end = after + 1;
        else if (begin) {
            const auto before = source.find_last_not_of(" \t\r\n", begin - 1);
            if (before != std::string::npos && source[before] == ',') begin = before;
        }
        result.erase(begin, end - begin);
    } else {
        std::vector<Range> ranges;
        if (server->is_inline())
            ranges.push_back(line_range(source, offset(source, entry->first.source().begin), offset(source, server->source().end)));
        else table_ranges(source, *server, ranges);
        std::sort(ranges.begin(), ranges.end());
        std::vector<Range> merged;
        for (const auto& range : ranges) {
            if (!merged.empty() && range.first <= merged.back().second)
                merged.back().second = std::max(range.second, merged.back().second);
            else merged.push_back(range);
        }
        for (auto i = merged.rbegin(); i != merged.rend(); ++i) result.erase(i->first, i->second - i->first);
    }
    container->erase("shin");
    const auto actual = toml::parse(result);
    if (container->empty() && !actual.contains("mcp_servers")) expected.erase("mcp_servers");
    if (actual != expected) throw Error("client-config-invalid", "TOML validation failed; the original file was preserved.");
    return result;
}
std::string rebind_toml_command(const std::string& source, const std::string& command) {
    auto expected = toml::parse(source);
    auto* server = expected["mcp_servers"]["shin"].as_table();
    if (!server || !server->get_as<std::string>("command"))
        throw Error("client-config-invalid", "The Shin command is missing from the TOML settings.");
    const auto span = server->get("command")->source();
    const auto begin = offset(source, span.begin), end = offset(source, span.end);
    auto result = source;
    result.replace(begin, end - begin, Json(command).dump());
    server->insert_or_assign("command", command);
    if (toml::parse(result) != expected)
        throw Error("client-config-invalid", "TOML validation failed; the original file was preserved.");
    return result;
}
std::string merge_toml(const std::string& source, const Json& desired) {
    auto parsed = toml::parse(source);
    auto expected = parsed;
    const auto* container = parsed["mcp_servers"].as_table();
    if (parsed.contains("mcp_servers") && !container) throw Error("client-config-invalid", "mcp_servers must be a TOML table.");
    const auto* previous = container ? container->get("shin") : nullptr;
    const auto before = previous ? node_json(*previous) : Json();
    const auto after = merge_server(before, desired, false);
    if (before == after) return source;
    std::string result = source;
    if (previous) {
        const auto* server = previous->as_table();
        if (!server) throw Error("client-config-invalid", "The shin entry must be a TOML table.");
        std::vector<std::pair<toml::source_region, std::string>> edits;
        if (before.at("args") != after.at("args")) {
            edits.emplace_back(server->get("args")->source(), after.at("args").dump());
            toml::array args; for (const auto& a : after.at("args")) args.push_back(a.get<std::string>());
            expected["mcp_servers"]["shin"].as_table()->insert_or_assign("args", std::move(args));
        }
        if (before.contains("enabled") && before.at("enabled") != after.at("enabled")) {
            edits.emplace_back(server->get("enabled")->source(), "true");
            expected["mcp_servers"]["shin"].as_table()->insert_or_assign("enabled", true);
        }
        std::sort(edits.begin(), edits.end(), [](const auto& a, const auto& b) { return a.first.begin > b.first.begin; });
        for (const auto& [span, value] : edits) {
            const auto begin = offset(source, span.begin), end = offset(source, span.end);
            result.replace(begin, end - begin, value);
        }
    } else {
        const auto command = Json(desired.at("command")).dump(), args = desired.at("args").dump();
        if (container && container->is_inline()) {
            const auto at = offset(source, container->source().begin) + 1;
            result.insert(at, " shin = { command = " + command + ", args = " + args + " }" + (container->empty() ? " " : ", "));
        } else result += "\n[mcp_servers.shin]\ncommand = " + command + "\nargs = " + args + "\n";
        if (!expected.contains("mcp_servers")) expected.insert("mcp_servers", toml::table{});
        toml::array arguments; for (const auto& arg : desired.at("args")) arguments.push_back(arg.get<std::string>());
        expected["mcp_servers"].as_table()->insert("shin", toml::table{{"command", desired.at("command").get<std::string>()}, {"args", std::move(arguments)}});
    }
    if (toml::parse(result) != expected) throw Error("client-config-invalid", "TOML validation failed; the original file was preserved.");
    return result;
}
}
