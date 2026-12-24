#include "inspection_inputs.h"
#include "script_modules.h"
#include "script_surface.h"

namespace shin::context {
namespace {

struct Origin {
    std::string path, name, kind;
    int line = 0;
    bool type_only = false;
    std::string issue;
    Json via = Json::array();
    int type_line = 0;
    std::string type_kind{};

    void restrict_to_type() {
        type_only = true;
        if (type_line) {
            line = type_line;
            kind = type_kind;
            type_line = 0;
        }
    }

    bool same_binding(const Origin& other) const {
        return issue.empty() && other.issue.empty() && path == other.path &&
               name == other.name && line == other.line && type_only == other.type_only &&
               type_line == other.type_line;
    }
};

using Exports = std::map<std::string, Origin>;

// A star never forwards default, and explicit names shadow all stars even
// when their own resolution failed. Deduplicate diamonds by declaration,
// not by spelling. A missing module is not proof that a name is unique.
class Surface {
public:
    Surface(InspectionInputs& files, InspectionRows& rows) : files_(files), rows_(rows) {}

    void emit(const std::string& path) {
        if (!source_script_path(path)) { rows_.gaps.insert("unsupported-module"); return; }
        // Reserve one of the 16 input slots for the entry module itself.
        rows_.page_limit = 15;
        const auto* result = visit(path);
        if (!result) return;
        for (const auto& [name, origin] : *result) {
            if (rows_.total < rows_.offset || rows_.items.size() == rows_.page_limit) {
                ++rows_.total;
                continue;
            }
            Json row = {{"name", name}, {"via", origin.via}};
            if (!origin.issue.empty()) {
                row["status"] = origin.issue;
                rows_.gaps.insert(origin.issue);
            } else {
                row.update({{"status", "resolved"}, {"path", origin.path}, {"line", origin.line},
                    {"declared_name", origin.name}, {"declaration_kind", origin.kind},
                    {"export_kind", origin.type_only ? "type" :
                        (origin.type_line || origin.kind == "class_declaration" || origin.kind == "enum_declaration" ||
                         origin.kind == "abstract_class_declaration") ? "type-and-value" : "value"}});
            }
            if (origin.type_line) {
                row["type_line"] = origin.type_line;
                row["type_kind"] = origin.type_kind;
            }
            rows_.add(std::move(row));
        }
    }

private:
    InspectionInputs& files_;
    InspectionRows& rows_;
    std::map<std::string, Exports> cache_;
    std::set<std::string> active_, failed_;
    std::size_t work_ = 1024;

    static Origin problem(const std::string& issue) {
        Origin result;
        result.issue = issue;
        return result;
    }
    bool spend() {
        if (work_) { --work_; return true; }
        rows_.gaps.insert("export-work-limit");
        return false;
    }

    const Exports* visit(const std::string& path) {
        if (failed_.contains(path)) return nullptr;
        if (active_.contains(path)) { rows_.gaps.insert("cycle"); return nullptr; }
        if (const auto found = cache_.find(path); found != cache_.end()) return &found->second;
        if (active_.size() >= 8 || !files_.available(path)) {
            rows_.gaps.insert("module-budget");
            return nullptr;
        }
        auto syntax = script_interface(files_.read(path), path);
        if (!syntax.complete) {
            failed_.insert(path);
            rows_.gaps.insert("incomplete-module-syntax");
            return nullptr;
        }
        auto& result = cache_[path];
        active_.insert(path);
        // TypeScript permits a type and a value to share a name. Resolve
        // the two namespaces separately, without accepting duplicate values.
        using LocalKey = std::pair<std::string, bool>;
        std::map<LocalKey, const ScriptExport*> locals;
        for (const auto& local : syntax.locals) {
            auto [it, inserted] = locals.emplace(LocalKey{local.name, local.type_only}, &local);
            if (!inserted) it->second = nullptr;
        }
        std::set<std::string> explicit_names;
        for (const auto& entry : syntax.exports)
            if (entry.kind != "star") explicit_names.insert(entry.name);
        bool uncertain_star = false;
        std::set<std::string> forwarded;
        // Expand stars first, so the public name order is stable across
        // pages. Named re-exports need no I/O until their page is selected.
        const bool root = active_.size() == 1;
        if (root) std::stable_partition(syntax.exports.begin(), syntax.exports.end(),
            [](const auto& entry) { return entry.kind == "star"; });
        std::set<std::string> page;
        bool planned = false;
        for (const auto& entry : syntax.exports) {
            if (root && entry.kind != "star") {
                if (!planned) {
                    planned = true;
                    auto names = explicit_names;
                    for (const auto& [name, _] : result) names.insert(name);
                    std::size_t index = 0;
                    for (const auto& name : names) {
                        if (index++ >= rows_.offset && page.size() < rows_.page_limit) page.insert(name);
                        else if (explicit_names.contains(name)) result.try_emplace(name);
                    }
                }
                if (!page.contains(entry.name)) continue;
            }
            if (!spend()) { uncertain_star |= entry.kind == "star"; break; }
            const auto step = [&](const std::string& name, Origin origin) {
                if (origin.via.size() >= 8) origin = problem("module-budget");
                origin.via.insert(origin.via.begin(), Json{{"path", path}, {"line", entry.line}, {"name", name}});
                if (entry.type_only) origin.restrict_to_type();
                auto [it, inserted] = result.try_emplace(name, std::move(origin));
                if (inserted) return;
                auto& old = it->second;
                if (entry.kind == "star" && old.same_binding(origin)) return;
                if (old.issue.empty() && origin.issue.empty() && old.type_only != origin.type_only &&
                    old.path == origin.path && old.name == origin.name && !old.type_line && !origin.type_line) {
                    if (old.type_only) std::swap(old, origin);
                    old.type_line = origin.line;
                    old.type_kind = origin.kind;
                } else old = problem("ambiguous-export");
            };
            const auto* target = &entry;
            if (entry.kind == "local" || entry.kind == "signature") {
                auto it = locals.find({entry.original, entry.type_only});
                if (it == locals.end()) it = locals.find({entry.original, !entry.type_only});
                if (it == locals.end() || !it->second) {
                    step(entry.name, problem(it == locals.end() ? "unresolved-local" : "ambiguous-local"));
                    continue;
                }
                target = it->second;
            }
            if (target->module.empty()) {
                step(entry.name, {path, target->original, target->kind, target->line, target->type_only, {}});
                continue;
            }
            const auto matches = relative_script_modules(files_.bindings, path, target->module);
            const auto* exports = matches.size() == 1 ? visit(matches.front()) : nullptr;
            if (!exports) {
                std::string issue = matches.size() > 1 ? "ambiguous-module" : "unresolved-module";
                if (entry.kind == "star") {
                    rows_.gaps.insert(issue);
                    uncertain_star = true;
                    // A missing wildcard has no individual name to page through.
                    // Keep its source locator so the caller can inspect it.
                    if (path.size() <= 256) {
                        auto& gaps = rows_.summary["wildcard_gaps"];
                        if (gaps.size() < 3) gaps.push_back({{"path", path}, {"line", entry.line}, {"reason", issue}});
                    }
                } else step(entry.name, problem(issue));
            } else if (entry.kind == "star") {
                for (const auto& [name, origin] : *exports) {
                    if (!spend()) { uncertain_star = true; break; }
                    if (name == "default" || explicit_names.contains(name)) continue;
                    forwarded.insert(name);
                    step(name, origin);
                }
            } else {
                const auto found = exports->find(target->original);
                auto origin = found == exports->end() ? problem("unresolved-export") : found->second;
                if (target->type_only) origin.restrict_to_type();
                step(entry.name, std::move(origin));
            }
        }
        if (root)
            for (const auto& name : explicit_names) result.try_emplace(name, problem("export-work-limit"));
        if (uncertain_star)
            for (const auto& name : forwarded) result[name] = problem("incomplete-wildcard");
        active_.erase(path);
        return &result;
    }
};
} // namespace

void inspect_script_surface(InspectionInputs& files, const std::string& path, InspectionRows& rows) {
    rows.summary["scope"] = "relative-es-module-exports";
    Surface(files, rows).emit(path);
}
} // namespace shin::context
