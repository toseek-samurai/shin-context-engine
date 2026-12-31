#include "source_relations.h"

namespace shin::context {
namespace {

using Rule = NativeDirective;
using Roots = std::set<std::string>;
using Groups = std::map<std::string, Roots>;

// Directories end with a slash. No probing outside the selected inventory.
struct HeaderSearch {
    Groups modules;
    // No build rules permits the file-local heuristic. A known conflict or
    // an unexpanded search root must suppress even that fallback.
    Roots no_roots;
    std::deque<Roots> directories;
    std::map<std::string, const Roots*> targets;

    void cmake(const std::vector<Rule>& rules) {
        std::map<std::string_view, Roots*> roots;
        for (const auto& rule : rules) {
            if (rule.kind == Rule::unknown_include_dir) roots[rule.name] = nullptr;
            if (rule.kind != Rule::include_dir) continue;
            auto [it, fresh] = roots.try_emplace(rule.name, nullptr);
            if (fresh) it->second = &directories.emplace_back();
            if (it->second) it->second->insert(rule.value);
        }
        for (const auto& rule : rules) {
            if (rule.kind != Rule::source) continue;
            const auto found = roots.find(rule.name);
            const auto* entry = found == roots.end() ? &no_roots : found->second;
            auto [it, fresh] = targets.try_emplace(rule.value, entry);
            if (!fresh && it->second && (!entry || *it->second != *entry)) it->second = nullptr;
        }
    }

    void collect(const std::vector<std::string>& paths, const std::vector<SourceRelationInputs>& inputs) {
        constexpr std::string_view suffix = ".Build.cs";
        std::map<std::string, std::string> public_roots;
        for (std::size_t i = 0; i < paths.size(); ++i) {
            if (!paths[i].ends_with(suffix)) continue;
            const auto root = paths[i].substr(0, paths[i].find_last_of('/') + 1);
            const auto name = paths[i].substr(root.size(), paths[i].size() - root.size() - suffix.size());
            // Even an unparsed duplicate prevents naming a module uniquely.
            const auto [it, unique] = public_roots.emplace(name, "");
            if (!unique) { it->second.clear(); continue; }
            for (const auto& rule : inputs[i].native)
                if (rule.kind == Rule::module && rule.name == name) it->second = root + "Public/";
        }
        for (std::size_t i = 0; i < paths.size(); ++i) {
            if (paths[i].ends_with(suffix)) {
                const auto root = paths[i].substr(0, paths[i].find_last_of('/') + 1);
                auto& dirs = modules[root];
                for (const auto& rule : inputs[i].native) {
                    if (rule.kind == Rule::module) {
                        dirs.insert(root + "Public/");
                        dirs.insert(root + "Private/");
                    } else if (rule.kind == Rule::dependency) {
                        const auto dep = public_roots.find(rule.name);
                        if (dep != public_roots.end() && !dep->second.empty()) dirs.insert(dep->second);
                    }
                }
            } else if (paths[i] == "CMakeLists.txt" || paths[i].ends_with("/CMakeLists.txt")) {
                cmake(inputs[i].native);
            }
        }
    }

    const Roots* lookup(const std::string& path) const {
        const auto target = targets.find(path);
        if (target != targets.end()) return target->second;
        if (modules.empty()) return &no_roots;
        auto folder = path;
        for (;;) {
            folder.resize(folder.find_last_of('/') + 1);
            if (const auto it = modules.find(folder); it != modules.end()) return &it->second;
            if (folder.empty()) return &no_roots;
            folder.pop_back();
        }
    }
};

void bind_file(const std::string& path, const Roots& dirs, const std::set<std::string>& indexed,
               SourceRelationInputs& input) {
    std::set<std::string> headers;
    for (const auto& item : input.native) {
        if (item.kind != Rule::header) continue;
        // The file-local pass already rejected ambiguous sibling/include
        // candidates. Extra roots must agree, even when a local match exists.
        auto target = item.value;
        if (!dirs.empty() && item.name.find("..") == item.name.npos) {
            for (const auto& dir : dirs) {
                const auto candidate = dir + item.name;
                if (!indexed.contains(candidate)) continue;
                if (!target.empty() && target != candidate) { target.clear(); break; }
                target = candidate;
            }
        }
        if (target.empty() || target == path) continue;
        input.direct.push_back({path, "source-include", item.name, item.name, "", target, item.line});
        if (target.ends_with(".h")) headers.insert(target);
    }
    if (headers.size() > 16) return;
    for (const auto& item : input.native) {
        if (item.kind != Rule::declaration && item.kind != Rule::call) continue;
        for (const auto& header : headers) {
            const auto scope = "member:c-api:" + header;
            if (item.kind == Rule::declaration)
                input.bindings.push_back({scope, item.name, path, "", item.line, item.end, "syntax-declaration"});
            else input.references.push_back({scope, path, item.name, item.line, "source-call"});
        }
    }
}
} // namespace

void bind_native_headers(const std::vector<std::string>& paths, const std::set<std::string>& indexed,
                         std::vector<SourceRelationInputs>& inputs) {
    if (std::none_of(inputs.begin(), inputs.end(), [](const auto& in) { return !in.native.empty(); })) return;
    HeaderSearch search;
    search.collect(paths, inputs);
    for (std::size_t i = 0; i < paths.size(); ++i) {
        auto& input = inputs[i];
        if (input.native.empty()) continue;
        if (indexed.contains(paths[i])) {
            if (const auto* dirs = search.lookup(paths[i])) bind_file(paths[i], *dirs, indexed, input);
        }
        std::vector<NativeDirective>().swap(input.native);
    }
}
} // namespace shin::context
