#include "../src/mcp_followups.h"
#include <iostream>
#include <stdexcept>

using namespace shin::observer;
int main() {
    try {
        const auto require = [](bool value) { if (!value) throw std::runtime_error("follow-up binding assertion"); };
        const auto refused = [&](McpFollowups& cache, const std::string& key) {
            try { (void)cache.resolve(key); } catch (const Error& error) {
                require(error.code == "mcp-query-binding-required"); return;
            }
            throw std::runtime_error("ambiguous, missing or expired binding was reused");
        };
        McpFollowups cache;
        refused(cache, "");
        auto first = cache.begin("one:chat");
        refused(cache, "one:chat");
        first->complete({"snapshot-a", "parent-a"});
        require(cache.resolve("one:chat").snapshot == "snapshot-a");
        require(cache.resolve("one:chat").parent == "parent-a");
        refused(cache, "one:other-chat"); refused(cache, "two:chat");
        auto left = cache.begin("one:chat");
        auto right = cache.begin("one:chat");
        left->complete({"snapshot-b", "parent-b"});
        right->complete({"snapshot-c", "parent-c"});
        refused(cache, "one:chat");
        cache.begin("one:chat")->complete({"snapshot-d", "parent-d"});
        require(cache.resolve("one:chat").snapshot == "snapshot-d");
        { auto failed = cache.begin("one:chat"); }
        refused(cache, "one:chat");
        McpFollowups expired(std::chrono::seconds{0});
        expired.begin("one:chat")->complete({"snapshot", "parent"});
        refused(expired, "one:chat");
        McpFollowups bounded;
        for (int i = 0; i < 129; ++i)
            bounded.begin(std::to_string(1000 + i))->complete({"snapshot", "parent"});
        refused(bounded, "1000");
        require(bounded.resolve("1128").snapshot == "snapshot");
        McpReadWindows windows;
        const auto now = std::chrono::steady_clock::now();
        const auto ordinary = now + std::chrono::milliseconds(500);
        const auto end = now + std::chrono::seconds(12);
        const Json scope{{"project", "project-a"}, {"session_id", "chat"}};
        const Json rows = Json::array({Json{{"path", "src/box.py"}}});
        Json read = scope;
        read.update({{"parent_request_id", "first"}, {"snapshot", "binding-a"}, {"path", "src/box.py"}});
        require(windows.deadline(read, ordinary) == ordinary);
        windows.remember(scope, "first", "binding-a", rows, end);
        require(windows.deadline(read, ordinary) == end);
        // Another read cannot renew a deadline, or shorten an ordinary wait.
        require(windows.deadline(read, end - std::chrono::seconds(1)) == end);
        require(windows.deadline(read, end + std::chrono::seconds(1)) == end + std::chrono::seconds(1));
        for (const char* field : {"session_id", "project", "snapshot", "path", "parent_request_id"}) {
            auto other = read;
            other.erase(field);
            require(windows.deadline(other, ordinary) == ordinary);
            other[field] = "different";
            require(windows.deadline(other, ordinary) == ordinary);
        }
        auto numbered = scope;
        numbered["parent_request_id"] = "first";
        numbered["source_numbers"] = Json::array({1});
        require(windows.deadline(numbered, ordinary) == end);
        for (const auto& invalid : {Json::array(), Json::array({0}), Json::array({2}), Json::array({1,1}), Json("1")}) {
            numbered["source_numbers"] = invalid;
            require(windows.deadline(numbered, ordinary) == ordinary);
        }
        for (int n = 0; n < 8; ++n) windows.remember(scope, std::to_string(n), "binding-a", rows, end);
        require(windows.deadline(read, ordinary) == ordinary);
        std::cout << "Follow-up scope, concurrency, expiry and capacity passed.\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
