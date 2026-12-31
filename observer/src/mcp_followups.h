#pragma once
#include "shin/observer/local_project.h"
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>

namespace shin::observer {

// Admission metadata only. No text, native snapshot resolution or permission
// survives here. The adapter owns the lock and the original query deadline.
class McpReadWindows {
    using Time = std::chrono::steady_clock::time_point;
    struct Receipt {
        std::string parent, scope, snapshot;
        std::vector<std::string> paths;
        Time until;
    };
    std::deque<Receipt> recent;

    static std::string scope(const Json& args) {
        return digest(Json::array({args.value("project", Json()), args.value("session_id", Json())}).dump());
    }
public:
    void remember(const Json& args, const std::string& parent, const std::string& snapshot,
                  const Json& locators, Time until) {
        if (parent.empty() || snapshot.empty() || !locators.is_array() || locators.empty()) return;
        Receipt entry{parent, scope(args), snapshot, {}, until};
        for (const auto& row : locators) entry.paths.push_back(row.at("path").get<std::string>());
        if (recent.size() == 8) recent.pop_front();
        recent.push_back(std::move(entry));
    }

    Time deadline(const Json& args, Time ordinary) const {
        if (!args.is_object() || !args.contains("parent_request_id")) return ordinary;
        for (const auto& entry : recent) {
            if (entry.until <= ordinary || args.at("parent_request_id") != entry.parent ||
                scope(args) != entry.scope) continue;
            if (args.contains("snapshot") && args.at("snapshot") != entry.snapshot) return ordinary;
            if (args.contains("source_numbers")) {
                // select() will also require the latest unambiguous session
                // binding to still name this exact parent at dispatch.
                const auto& numbers = args.at("source_numbers");
                if (!args.contains("session_id") || args.contains("path") || args.contains("range") ||
                    !numbers.is_array() || numbers.empty() || numbers.size() > 4) return ordinary;
                std::set<std::size_t> seen;
                for (const auto& number : numbers)
                    if (!number.is_number_integer() || number < 1 || number > entry.paths.size() ||
                        !seen.insert(number.get<std::size_t>()).second) return ordinary;
                return entry.until;
            }
            // An implicit path binding may change while another query runs.
            if (!args.contains("snapshot") || !args.contains("path")) return ordinary;
            for (const auto& path : entry.paths)
                if (args.at("path") == path) return entry.until;
        }
        return ordinary;
    }
};

// Volatile adapter convenience, never authority. Native reads still validate the
// pinned snapshot, route and selected source. No identity is persisted here.
class McpFollowups {
    using Clock = std::chrono::steady_clock;
    struct Entry {
        std::string snapshot, parent;
        Json locators;
        Clock::time_point at;
        std::size_t active = 0;
        bool ambiguous = false;
    };
public:
    struct Binding { std::string snapshot, parent; Json locators{}; };

    // Project only locator metadata from the bounded query envelope.
    // Never keep the question, body text or a separate copy of the view.
    static Json locators(const Json& result) {
        const auto it = result.find("source_context");
        if (it == result.end() || !it->is_string()) return nullptr;
        std::string_view view = it->get_ref<const std::string&>();
        if (!view.starts_with("SHIN ") || view.size() > 8192) return nullptr;
        const auto first = view.find('\n');
        if (first == view.npos) return nullptr;
        const auto header = Json::parse(view.substr(5, first - 5));
        if (header.value("schema_version", "") != "shin.source-view.v2" ||
            header.at("snapshot_id") != result.at("snapshot_id")) return nullptr;
        const auto& columns = header.at("locator_columns");
        Json rows = Json::array();
        for (view.remove_prefix(first + 1); !view.empty();) {
            const auto end = view.find('\n');
            if (end == view.npos) return nullptr;
            const auto line = view.substr(0, end);
            view.remove_prefix(end + 1);
            if (!line.starts_with("SOURCE ")) continue;
            const auto prefix = "SOURCE " + std::to_string(rows.size() + 1) + " ";
            if (rows.size() == 12 || !line.starts_with(prefix)) return nullptr;
            const auto fields = Json::parse(line.substr(prefix.size()));
            if (!fields.is_array() || fields.size() != columns.size()) return nullptr;
            Json row;
            for (std::size_t i = 0; i < columns.size(); ++i) {
                const auto& name = columns.at(i).get_ref<const std::string&>();
                if (name == "path" || name == "span_hash" || name == "source_content_hash") row[name] = fields.at(i);
                if (name == "byte_start" || name == "byte_end") row["range"][name] = fields.at(i);
            }
            if (row.size() != 4 || row.at("range").size() != 2) return nullptr;
            rows.push_back(std::move(row));
        }
        return rows.size() == header.at("bodies") ? rows : Json(nullptr);
    }

    Json select(const std::string& key, const std::string& parent, std::string& snapshot, const Json& numbers) {
        if (parent.empty() || key.empty() || !numbers.is_array() || numbers.empty() || numbers.size() > 4)
            throw Error("invalid-arguments", "Supply session_id, parent_request_id and one to four distinct SOURCE numbers.");
        const auto binding = resolve(key);
        if (parent != binding.parent || (!snapshot.empty() && snapshot != binding.snapshot) || !binding.locators.is_array())
            throw Error("mcp-query-binding-required", "Use the latest unambiguous query for this project and session or read by explicit snapshot, path and range.");
        std::set<std::size_t> seen;
        Json selection = Json::array();
        for (const auto& number : numbers) {
            if (!number.is_number_integer() || number < 1 || number > binding.locators.size() ||
                !seen.insert(number.get<std::size_t>()).second)
                throw Error("invalid-arguments", "Choose distinct SOURCE numbers from the parent query.");
            selection.push_back(binding.locators.at(number.get<std::size_t>() - 1));
        }
        snapshot = binding.snapshot;
        return selection;
    }
    struct Query {
        McpFollowups& owner;
        std::string key;
        bool done = false;
        Query(McpFollowups& input, std::string identity) : owner(input), key(std::move(identity)) {}
        Query(const Query&) = delete;
        Query& operator=(const Query&) = delete;
        ~Query() { if (!done) owner.finish(key, {}); }
        void complete(Binding binding) { if (!done) { owner.finish(key, std::move(binding)); done = true; } }
    };
    explicit McpFollowups(std::chrono::seconds lifetime = std::chrono::minutes(15)) : lifetime_(lifetime) {}
    std::unique_ptr<Query> begin(const std::string& key) {
        if (key.empty()) return {};
        const std::lock_guard lock(mutex_);
        if (!entries_.contains(key) && entries_.size() >= 128) {
            auto oldest = entries_.end();
            for (auto it = entries_.begin(); it != entries_.end(); ++it)
                if (!it->second.active && (oldest == entries_.end() || it->second.at < oldest->second.at)) oldest = it;
            if (oldest == entries_.end()) return {};
            entries_.erase(oldest);
        }
        auto& entry = entries_[key];
        if (entry.active == 0) entry.ambiguous = false;
        else entry.ambiguous = true;
        ++entry.active;
        entry.snapshot.clear(); entry.parent.clear(); entry.locators = nullptr; entry.at = Clock::now();
        return std::unique_ptr<Query>(new Query{*this, key});
    }
    Binding resolve(const std::string& key) {
        const std::lock_guard lock(mutex_);
        const auto found = entries_.find(key);
        if (key.empty() || found == entries_.end() || found->second.active || found->second.ambiguous ||
            found->second.snapshot.empty() || Clock::now() - found->second.at >= lifetime_)
            throw Error("mcp-query-binding-required", "Run one shin_query for this project with the same real session_id, or pass the exact returned snapshot. Concurrent queries require an explicit snapshot; no project or session is inferred.");
        return {found->second.snapshot, found->second.parent, found->second.locators};
    }
private:
    void finish(const std::string& key, Binding binding) {
        const std::lock_guard lock(mutex_);
        auto found = entries_.find(key);
        if (found == entries_.end()) return;
        auto& entry = found->second;
        if (entry.active) --entry.active;
        if (entry.active == 0 && !entry.ambiguous) {
            entry.snapshot = std::move(binding.snapshot); entry.parent = std::move(binding.parent); entry.at = Clock::now();
            entry.locators = std::move(binding.locators);
        }
    }
    std::mutex mutex_;
    std::map<std::string, Entry> entries_;
    std::chrono::seconds lifetime_;
};
} // namespace shin::observer
