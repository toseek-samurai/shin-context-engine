#include "source_relations.h"
#include <iomanip>
#include <pugixml/pugixml.hpp>
#include <re2/re2.h>

namespace shin::context {
namespace {

bool atom(const std::string& text) {
    return !text.empty() && text.size() <= 180 && std::all_of(text.begin(), text.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '.' || ch == '-' || ch == '_';
    });
}

std::string local_path(const fs::path& base, const std::string& dir, const char* name) {
    if (dir.empty() || dir.size() > 512 || dir.starts_with('/') ||
        dir.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./-") != dir.npos)
        return {};
    auto target = (base / dir / name).lexically_normal().generic_string();
    return target.starts_with("../") ? "" : target;
}

// Model project-local declarations only. No settings, external parent lookup,
// lifecycle, dependency management, generated properties or plugin execution.
void maven(const std::string& path, const std::string& text,
           const SourceMembership& files, SourceRelationInputs& links) {
    pugi::xml_document doc;
    if (!doc.load_buffer(text.data(), text.size(), pugi::parse_minimal, pugi::encoding_utf8)) return;
    auto project = doc.child("project");
    if (!project) return;
    const auto dir = fs::path(path).parent_path();
    std::vector<std::size_t> starts{0};
    for (std::size_t i = 0; i < text.size(); ++i) if (text[i] == '\n') starts.push_back(i + 1);
    const auto line = [&](pugi::xml_node node) {
        const auto offset = static_cast<std::size_t>(node.offset_debug());
        return static_cast<int>(std::upper_bound(starts.begin(), starts.end(), offset) - starts.begin());
    };
    for (auto node : project.child("modules").children("module")) {
        if (links.direct.size() >= 512) break;
        auto target = local_path(dir, node.child_value(), "pom.xml");
        if (target.empty() || target == path || !files.contains(target)) continue;
        links.direct.push_back({path, "source-module", node.child_value(), node.child_value(), "", target, line(node)});
    }
    const auto parent = project.child("parent");
    const auto own = [&](const char* field) -> std::string {
        return project.child(field) ? project.child_value(field) : parent.child_value(field);
    };
    const auto group = own("groupId"), version = own("version");
    const std::string artifact = project.child_value("artifactId");
    if (!atom(group) || !atom(version) || !atom(artifact)) return;
    auto root = path;
    if (parent) {
        const std::string relative = parent.child("relativePath") ? parent.child_value("relativePath") : "../pom.xml";
        if (relative.empty() || !relative.ends_with("pom.xml")) return;
        root = local_path(dir, relative, "");
        if (root.ends_with('/')) root.pop_back();
        if (root.empty() || !files.contains(root)) return;
    }
    const auto scope = "maven:" + root + ":" + version;
    auto at = line(project.child("artifactId"));
    links.bindings.push_back({scope, group + ":" + artifact, path, "", at, at, "syntax-declaration"});
    for (auto node : project.child("dependencies").children("dependency")) {
        if (links.references.size() >= 512) break;
        std::string other = node.child_value("groupId"), name = node.child_value("artifactId");
        const std::string revision = node.child_value("version");
        if (other == "${project.groupId}") other = group;
        if (other != group || !atom(name) || (!revision.empty() && revision != version && revision != "${project.version}"))
            continue;
        links.references.push_back({scope, path, group + ":" + name, line(node.child("artifactId")), "source-dependency"});
    }
}

// Local, literal CMake target membership only. Read a complete simple
// command before emitting anything. Stop at unknown quoting or nesting
// rather than treating the middle of a multiline value as a declaration.
void cmake_headers(const fs::path& dir, std::string_view text, SourceRelationInputs& links) {
    if (text.find("#[[") != text.npos || text.find("#[=") != text.npos) return;
    static const re2::RE2 command(R"cm((?:\s|#[^\n]*\n)*([a-zA-Z0-9_]+)\s*\(((?:[^()#"'\[\]\\]|"[^"\\\n]*")*)\))cm");
    std::vector<NativeDirective> rules;
    int nesting = 0;
    while (!text.empty()) {
        std::string op, args;
        if (!re2::RE2::Consume(&text, command, &op, &args)) break;
        for (auto& ch : op) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        if (op == "if" || op == "while" || op == "foreach" || op == "function" || op == "macro" || op == "block") {
            ++nesting;
            continue;
        }
        if (op == "endif" || op == "endwhile" || op == "endforeach" || op == "endfunction" ||
            op == "endmacro" || op == "endblock") {
            if (!nesting) break;
            --nesting;
            continue;
        }
        if (nesting) continue;
        const bool dirs = op == "target_include_directories";
        if (!dirs && op != "add_library" && op != "add_executable" && op != "target_sources") continue;
        // The command grammar accepts only balanced, unescaped quotes.
        // Consume each literal as one field, including embedded spaces.
        std::istringstream fields(args);
        std::string target;
        if (!(fields >> std::quoted(target)) || !atom(target)) continue;
        bool usable = !dirs && op != "target_sources";
        bool unknown_root = false;
        for (std::string word; fields >> std::quoted(word);) {
            if (word == "PRIVATE" || word == "PUBLIC" || word == "INTERFACE") {
                usable = word != "INTERFACE";
                continue;
            }
            if (!usable || word == "SYSTEM" || word == "BEFORE" || word == "AFTER") continue;
            if (word.empty()) continue;
            if (word.size() > 512 || word.starts_with('/') ||
                word.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./- ") != word.npos) {
                unknown_root = dirs;
                continue;
            }
            if (!dirs && !source_program_path(word)) continue;
            auto path = (dir / word).lexically_normal().generic_string();
            if (path == ".." || path.starts_with("../")) {
                unknown_root = dirs;
                continue;
            }
            if (dirs) {
                if (path == ".") path.clear();
                if (!path.empty() && !path.ends_with('/')) path += '/';
            }
            if (rules.size() == 512) return;
            rules.push_back({dirs ? NativeDirective::include_dir : NativeDirective::source, target, std::move(path)});
        }
        if (unknown_root) {
            if (rules.size() == 512) return;
            rules.push_back({NativeDirective::unknown_include_dir, target, {}});
        }
    }
    links.native = std::move(rules);
}

void cmake(const std::string& path, const std::string& text,
           const SourceMembership& files, SourceRelationInputs& links) {
    static const re2::RE2 decl(R"(^\s*add_(library|executable)\s*\(\s*([a-zA-Z0-9_.-]+)(?:\s|\)))");
    static const re2::RE2 subdir(R"(^\s*add_subdirectory\s*\(\s*([a-zA-Z0-9_./-]+)\s*\)\s*(?:#.*)?$)");
    static const re2::RE2 deps(R"(^\s*target_link_libraries\s*\(\s*([a-zA-Z0-9_.-]+)\s+([a-zA-Z0-9_. \t-]+)\)\s*(?:#.*)?$)");
    auto dir = fs::path(path).parent_path();
    cmake_headers(dir, text, links);
    auto root = dir;
    while (!root.empty() && files.contains((root.parent_path() / "CMakeLists.txt").generic_string()))
        root = root.parent_path();
    auto scope = "cmake:" + root.generic_string();
    std::istringstream in(text);
    std::string row, op, target, names;
    int line = 0;
    while (std::getline(in, row)) {
        ++line;
        if (links.direct.size() + links.bindings.size() + links.references.size() >= 512) break;
        // Stop before bracket literals or multiline strings can look like commands.
        if (row.find("[[") != row.npos || row.find("[=") != row.npos ||
            std::count(row.begin(), row.end(), '"') % 2) break;
        if (re2::RE2::PartialMatch(row, decl, &op, &target) && atom(target)) {
            links.bindings.push_back({scope, target, path, "", line, line, "syntax-declaration"});
        } else if (re2::RE2::FullMatch(row, subdir, &target)) {
            auto destination = local_path(dir, target, "CMakeLists.txt");
            if (!destination.empty() && destination != path && files.contains(destination))
                links.direct.push_back({path, "source-module", target, target, "", destination, line});
        } else if (re2::RE2::FullMatch(row, deps, &target, &names)) {
            std::istringstream args(names);
            for (std::string lib; args >> lib && links.references.size() < 512;) {
                if (lib == "PUBLIC" || lib == "INTERFACE" || lib == "PRIVATE" || lib == target || !atom(lib)) continue;
                links.references.push_back({scope, path, lib, line, "source-dependency"});
            }
        }
    }
}
} // namespace

void inspect_build_links(const std::string& path, const std::string& content,
                         const SourceMembership& files, SourceRelationInputs& links) {
    if (content.size() > 512 * 1024) return;
    if (path == "pom.xml" || path.ends_with("/pom.xml")) maven(path, content, files, links);
    if (path == "CMakeLists.txt" || path.ends_with("/CMakeLists.txt")) cmake(path, content, files, links);
}
} // namespace shin::context
