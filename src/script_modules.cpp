#include "script_modules.h"

namespace shin::context {
namespace {
using Key = std::pair<std::string, std::string>;
using Matches = std::vector<std::string>;

bool safe(std::string_view text) {
    return !text.empty() && text.size() <= 1024 && text.front() != '/' &&
        text.find_first_of(":\\") == text.npos &&
        std::none_of(text.begin(), text.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

std::string join(const std::string& dir, const std::string& name) {
    if (!safe(name)) return {};
    auto value = (fs::path(dir) / name).lexically_normal().generic_string();
    if (value == ".." || value.starts_with("../") || value.size() > 4096) return {};
    if (value.ends_with('/')) value.pop_back();
    return value;
}

const Json& member(const Json& object, std::string_view key) {
    static const Json empty;
    auto it = object.find(key);
    return it == object.end() ? empty : *it;
}

std::string value(const Json& item) {
    return item.is_string() ? item.get<std::string>() : std::string{};
}

// Allow comments and a trailing comma in project JSON. Never interpret
// strings as executable package metadata. Keep parser depth bounded.
Json configuration(std::string text) {
    std::size_t last = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '"') {
            ++i;
            while (i < text.size() && text[i] != '"') {
                if (text[i] == '\\') ++i;
                ++i;
            }
            if (i >= text.size()) return {};
        } else if (text.compare(i, 2, "//") == 0) {
            i = text.find('\n', i);
            if (i == text.npos) break;
            continue;
        } else if (text.compare(i, 2, "/*") == 0) {
            i = text.find("*/", i + 2);
            if (i == text.npos) return {};
            ++i;
            continue;
        } else if (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n') continue;
        else if ((text[i] == ']' || text[i] == '}') && text[last] == ',') text[last] = ' ';
        last = i;
    }
    struct Limit {};
    try {
        auto obj = Json::parse(text, [](int depth, auto, Json&) {
            if (depth > 48) throw Limit{};
            return true;
        }, false, true);
        if (obj.is_object()) return obj;
    } catch (const Limit&) { return {}; }
    return {};
}

struct Config {
    std::string base, paths_dir;
    Json paths;
};

struct Modules {
    std::unordered_set<std::string_view> files;
    std::map<std::string, Json> metadata;
    std::map<std::string, std::string> packages;
    std::map<std::string, Config> options;
    std::map<Key, Matches> cache;
    std::map<std::pair<std::string, bool>, std::string> nearest;

    explicit Modules(const std::set<std::string>& paths) {
        files.reserve(paths.size());
        for (const auto& path : paths) files.insert(path);
    }

    const std::string& closest(std::string dir, bool package) {
        auto [at, first] = nearest.try_emplace({dir, package});
        if (!first) return at->second;
        for (;;) {
            auto path = join(dir, package ? "package.json" : "tsconfig.json");
            if (files.contains(path)) return at->second = std::move(path);
            if (!package) {
                path = join(dir, "jsconfig.json");
                if (files.contains(path)) return at->second = std::move(path);
            }
            if (dir.empty()) return at->second;
            dir = fs::path(dir).parent_path().generic_string();
        }
    }

    Config config(const std::string& path, unsigned depth = 0) const {
        Config result;
        if (depth >= 8 || !metadata.contains(path)) return result;
        const auto& obj = metadata.at(path);
        const auto dir = fs::path(path).parent_path().generic_string();
        auto from = value(member(obj, "extends"));
        if (from.starts_with("./") || from.starts_with("../")) {
            if (!from.ends_with(".json")) from += ".json";
            result = config(join(dir, from), depth + 1);
        }
        const auto& compiler = member(obj, "compilerOptions");
        if (compiler.contains("baseUrl")) {
            result.base = join(dir, value(member(compiler, "baseUrl")));
            if (result.base.empty()) return {};
        }
        const auto& paths = member(compiler, "paths");
        if (paths.is_object() && paths.size() <= 256) {
            result.paths_dir = result.base.empty() ? dir : result.base;
            result.paths = paths;
        }
        return result;
    }

    void probe(const std::string& stem, Matches& hits, bool index_only = false) const {
        if (stem.empty()) return;
        auto take = [&](const std::string& path) {
            if (files.contains(path) && std::find(hits.begin(), hits.end(), path) == hits.end())
                hits.push_back(path);
        };
        if (!index_only) take(stem);
        auto ext = fs::path(stem).extension().generic_string();
        if (ext == ".js" || ext == ".jsx" || ext == ".mjs" || ext == ".cjs") {
            const auto base = stem.substr(0, stem.size() - ext.size());
            if (ext == ".js" || ext == ".jsx") { take(base + ".ts"); take(base + ".tsx"); }
            else take(base + (ext == ".mjs" ? ".mts" : ".cts"));
        }
        if (ext == ".ts" || ext == ".tsx" || ext == ".js" || ext == ".jsx" ||
            ext == ".mjs" || ext == ".cjs" || ext == ".cts" || ext == ".mts") return;
        for (const auto suffix : {".ts", ".tsx", ".js", ".jsx", ".mts", ".cts", ".mjs", ".cjs"}) {
            take(stem + suffix);
            if (!index_only) take(stem + "/index" + suffix);
        }
    }

    // Only explicit dependencies on a local workspace package or a listed
    // member of the same workspace may satisfy a bare package specifier.
    void package(const std::string& dir, const std::string& module, Matches& hits) {
        const auto first = module.find('/');
        const auto slash = module.starts_with('@') && first != module.npos ? module.find('/', first + 1) : first;
        const auto name = module.substr(0, slash);
        auto p = packages.find(name);
        if (p == packages.end() || p->second.empty()) return;
        const auto& file = closest(dir, true);
        if (!metadata.contains(file)) return;
        const auto& importer = metadata.at(file);
        bool local = file == p->second;
        for (const auto* kind : {"dependencies", "devDependencies", "peerDependencies", "optionalDependencies"})
            if (value(member(member(importer, kind), name)).starts_with("workspace:")) local = true;
        const auto package_dir = fs::path(p->second).parent_path().generic_string();
        if (!local) {
            const auto owner = closest(fs::path(package_dir).parent_path().generic_string(), true);
            if (owner.empty() || !metadata.contains(owner)) return;
            const auto base = fs::path(owner).parent_path().generic_string();
            const auto& ws = member(metadata.at(owner), "workspaces");
            const auto& list = ws.is_array() ? ws : member(ws, "packages");
            if (!list.is_array() || list.size() > 256) return;
            auto listed = [&](const std::string& item) {
                return std::any_of(list.begin(), list.end(), [&](const auto& entry) {
                    auto pattern = join(base, value(entry));
                    return pattern == item || (pattern.ends_with("/*") &&
                        pattern.substr(0, pattern.size() - 2) == fs::path(item).parent_path().generic_string());
                });
            };
            local = listed(package_dir) && (file == owner || listed(fs::path(file).parent_path().generic_string()));
        }
        if (!local) return;
        const auto& manifest = metadata.at(p->second);
        const auto& exports = member(manifest, "exports");
        std::string target;
        if (manifest.contains("exports")) {
            const auto key = slash == module.npos ? "." : "." + module.substr(slash);
            const auto& entry = member(exports, key);
            target = exports.is_string() && key == "." ? value(exports) : value(entry);
            // No environment choice is needed if both supported branches
            // have the same literal target. Never guess among conditions.
            if (entry.is_object() && entry.size() == 2 && entry.contains("types") &&
                entry.contains("default") && entry.at("types") == entry.at("default"))
                target = value(entry.at("default"));
            if (!target.starts_with("./")) return;
        } else if (slash != module.npos) target = module.substr(slash + 1);
        else {
            target = value(member(manifest, "main"));
            if (target.empty()) target = "index";
        }
        const auto path = join(package_dir, target);
        if (!package_dir.empty() && !path.starts_with(package_dir + "/")) return;
        probe(path, hits);
    }

    const Matches& resolve(const std::string& dir, const std::string& module) {
        auto [entry, first] = cache.try_emplace({dir, module});
        auto& hits = entry->second;
        if (!first || !safe(module)) return hits;
        if (module == "." || module == "..") {
            const auto index = join(dir, module + "/index");
            if (!index.empty()) probe(index, hits, true);
            return hits;
        }
        if (module.starts_with("./") || module.starts_with("../")) {
            probe(join(dir, module), hits);
            return hits;
        }
        const auto& path = closest(dir, false);
        auto [stored, fresh] = options.try_emplace(path);
        if (fresh) stored->second = config(path);
        const auto& opt = stored->second;
        const Json* targets = nullptr;
        std::string capture;
        std::size_t best = 0;
        for (const auto& [key, patterns] : opt.paths.items()) {
            if (key == module) { targets = &patterns; capture.clear(); break; }
            const auto star = key.find('*');
            if (star == key.npos || key.find('*', star + 1) != key.npos || (targets && star <= best) ||
                module.size() < key.size() - 1 || !module.starts_with(key.substr(0, star)) ||
                !module.ends_with(key.substr(star + 1))) continue;
            targets = &patterns;
            best = star;
            capture = module.substr(star, module.size() - key.size() + 1);
        }
        if (targets) {
            if (!targets->is_array() || targets->size() > 16) return hits;
            for (const auto& item : *targets) {
                auto pattern = value(item);
                if (const auto star = pattern.find('*'); star != pattern.npos) pattern.replace(star, 1, capture);
                probe(join(opt.paths_dir, pattern), hits);
            }
            return hits;
        }
        if (!opt.base.empty()) probe(join(opt.base, module), hits);
        if (hits.empty()) package(dir, module, hits);
        return hits;
    }
};

struct Exports {
    explicit Exports(const std::set<std::string>& incomplete) : partial(incomplete) {}
    const std::set<std::string>& partial;
    std::set<Key> direct;
    std::map<Key, std::vector<Key>> forwards;
    std::map<std::string_view, std::uint64_t> names;

    // Negative filter only. A collision costs a lookup, never a binding.
    // Fixed hash keeps the bounded walk identical on every platform.
    static std::uint64_t bit(std::string_view name) {
        std::uint32_t hash = 2166136261U;
        for (unsigned char byte : name) hash = (hash ^ byte) * 16777619U;
        return std::uint64_t{1} << (hash % 64);
    }

    void prepare() {
        for (const auto& key : direct) names[key.first] |= bit(key.second);
        for (const auto& [key, edges] : forwards)
            names[key.first] |= key.second == "*" ? ~std::uint64_t{0} : bit(key.second);
        for (const auto& path : partial) names[path] = ~std::uint64_t{0};
    }

    struct Traversal {
        unsigned visits = 64;
        unsigned probes = 96;
        std::string_view issue;
        std::optional<Key> fail(std::string_view reason) {
            issue = reason;
            return std::nullopt;
        }
    };

    // An empty result only proves absence when the walk completed. A
    // partial sibling, ambiguous target or exhausted budget vetoes a hit.
    std::optional<Key> chase(const Key& key, unsigned depth, Traversal& walk) const {
        if (!walk.visits || depth > 8) return walk.fail("export-budget");
        --walk.visits;
        if (direct.contains(key)) {
            if (forwards.contains(key)) return walk.fail("ambiguous-export");
            return key;
        }
        if (partial.contains(key.first)) return walk.fail("partial-module");
        auto edges = forwards.find(key);
        if (edges == forwards.end() && key.second != "default") edges = forwards.find({key.first, "*"});
        if (edges == forwards.end()) return std::nullopt;
        std::optional<Key> found;
        for (const auto& next : edges->second) {
            if (next.first.empty()) return walk.fail("unknown-module");
            if (!walk.probes || depth == 8) return walk.fail("export-budget");
            --walk.probes;
            if (next.second == "*") {
                const auto hint = names.find(next.first);
                if (hint != names.end() && !(hint->second & bit(key.second))) continue;
            }
            auto target = chase({next.first, next.second == "*" ? key.second : next.second}, depth + 1, walk);
            if (!walk.issue.empty()) return std::nullopt;
            if (!target) continue;
            if (found && *found != *target) return walk.fail("ambiguous-export");
            found = std::move(target);
        }
        return found;
    }
};
} // namespace

bool module_configuration(std::string_view path) {
    const auto name = path.substr(path.find_last_of('/') + 1);
    return name == "package.json" || name == "base.json" ||
        ((name.starts_with("tsconfig") || name.starts_with("jsconfig")) && name.ends_with(".json"));
}

void bind_script_modules(const std::vector<std::string>& paths, const std::set<std::string>& indexed,
                         const std::vector<std::string>& configurations,
                         std::vector<SourceRelationInputs>& inputs, const std::set<std::string>& partial) {
    if (std::none_of(inputs.begin(), inputs.end(), [](const auto& input) { return !input.script.empty(); })) return;
    Modules modules(indexed);
    Exports exports(partial);
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        if (!configurations[i].empty()) {
            auto obj = configuration(configurations[i]);
            if (obj.is_object()) {
                if (fs::path(paths[i]).filename() == "package.json") {
                    auto name = value(member(obj, "name"));
                    if (safe(name)) {
                        auto [entry, inserted] = modules.packages.emplace(name, paths[i]);
                        if (!inserted) entry->second.clear();
                    }
                }
                modules.metadata.emplace(paths[i], std::move(obj));
            }
        }
        for (const auto& b : inputs[i].bindings)
            if (b.scope.starts_with(kScriptExportScope)) exports.direct.emplace(paths[i], b.symbol);
    }
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        for (const auto& use : inputs[i].script) {
            if (use.kind != "forward") continue;
            const auto& hits = modules.resolve(fs::path(paths[i]).parent_path().generic_string(), use.module);
            exports.forwards[{paths[i], use.exported}].emplace_back(hits.size() == 1 ? hits.front() : "", use.name);
        }
    }
    exports.prepare();
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        auto& input = inputs[i];
        if (input.script.empty()) continue;
        const auto dir = fs::path(paths[i]).parent_path().generic_string();
        for (auto& use : input.script) {
            if (use.kind == "forward") continue;
            if (use.module.empty()) {
                input.references.push_back({std::string(kScriptLocalScope) + paths[i], paths[i], use.name,
                    use.line, use.kind, std::move(use.source_symbol), use.source_start_line});
                continue;
            }
            const auto& hits = modules.resolve(dir, use.module);
            if (use.kind == "source-import") {
                if (!hits.empty() || use.module == "." || use.module == ".." ||
                    use.module.starts_with("./") || use.module.starts_with("../"))
                    input.imports.push_back({paths[i], std::move(use.module), hits, use.line});
            } else if (hits.size() == 1) {
                Exports::Traversal walk;
                auto target = exports.chase({hits.front(), use.name}, 0, walk);
                if (target && target->first != paths[i])
                    input.references.push_back({std::string(kScriptExportScope) + target->first, paths[i],
                        target->second, use.line, use.kind, std::move(use.source_symbol), use.source_start_line});
                else if (!walk.issue.empty()) {
                    LinkRow diagnostic{paths[i], use.kind, use.name, use.name, "unresolved", "", use.line};
                    diagnostic.resolution_reason = walk.issue;
                    input.direct.push_back(std::move(diagnostic));
                }
            }
        }
        std::vector<ScriptUse>().swap(input.script);
    }
}
} // namespace shin::context
