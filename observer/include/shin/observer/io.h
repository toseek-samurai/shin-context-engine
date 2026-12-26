#pragma once

#include "build_version.h"

#include <nlohmann/json.hpp>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include "validation_diagnostic.h"

namespace shin::observer {
using Json = nlohmann::json;
namespace fs = std::filesystem;
inline constexpr std::size_t kMaximumStateBytes = 256U * 1024U;

class Error : public std::runtime_error {
public:
    Error(std::string code, const std::string& message, const Json& detail = nullptr)
        : std::runtime_error(message), code(std::move(code)), diagnostic(bounded_failure_diagnostic(detail)) {}
    std::string code;
    Json diagnostic;
};

inline Json error_json(const Error& error) {
    Json result{{"code", error.code}, {"message", error.what()}};
    if (!error.diagnostic.is_null()) result["diagnostic"] = error.diagnostic;
    return result;
}

std::string read_text(const fs::path& path, std::size_t maximum_bytes, bool private_only);
// The sink must not publish a result until all size and identity fences pass.
void stream_regular_file(const fs::path& path, std::size_t maximum_bytes,
                         const std::function<void(std::string_view)>& consume);
// Trusted per-user settings: owned, singly linked, no foreign writes; permits
// readable POSIX config files. Pinned directory/file checks bracket the read.
std::string read_user_config(const fs::path& path, std::size_t maximum_bytes);
fs::path current_executable_path();
std::string executing_image_identity();
Json parse_json(const std::string& text, std::size_t maximum_bytes = kMaximumStateBytes);
// macOS: persistent volume UUID + inode + birth time; no boot-local fallback.
// Windows: local NTFS volume GUID + file ID + creation time; no drive-letter ID.
std::string directory_identity(const fs::path& path, bool private_only = false);
// Create one private component under an existing non-symlink parent.
// Exclusive creation refuses every existing entry, including an owned directory.
void ensure_private_directory(const fs::path& path, bool exclusive = false);
bool write_private_archive(const fs::path& path, const std::string& content);
// Private file in a user-owned directory which may be readable by other users.
bool write_user_archive(const fs::path& path, const std::string& content);
void remove_user_archive(const fs::path& path, const std::string& expected_content,
                         std::size_t maximum_bytes = kMaximumStateBytes);
// Caller serializes writers. Publish complete bytes, never a truncated live file.
void replace_user_archive(const fs::path& path, const std::string& expected_content,
                          const std::string& content, const std::string& parent_identity);

// Same optimistic atomic replacement, accepting owned 0600/0644 config files
// and preserving their permission bits. Symlinks/hardlinks remain refused.
// Windows currently admits only the owner-private ACL used by profile relocation.
void replace_user_config(const fs::path& path, const std::string& expected_content,
                         const std::string& content, const std::string& parent_identity);

class StateStore {
public:
    StateStore(fs::path directory, bool writer, const std::string& expected_identity = {}, bool create_lock = true);
    ~StateStore();
    StateStore(const StateStore&) = delete;
    StateStore& operator=(const StateStore&) = delete;
    // One synchronous read against an already approved directory identity.
    // No descriptor, file bytes or access decision survive this call.
    static std::optional<Json> read_bound(const fs::path& directory, const std::string& expected_identity);
    // Compare the project state and config/state.json in one directory observation.
    static bool matches_project_state(const fs::path& directory, const std::string& identity, const Json& binding,
                                      const std::string& config_identity, const std::optional<Json>& settings);
    std::optional<Json> load() const;
    void save(const Json& state);
    void recover_pending();
    bool writer_present() const;
    bool recovered_pending() const;
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace shin::observer
