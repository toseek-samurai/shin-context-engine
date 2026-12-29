#pragma once
#include "io.h"

namespace shin::observer {
// An agent's explicit grants can include offline or detached folders. They do
// not allocate service readers or enroll projects. Bound configuration work
// independently of the service registry and the serialized catalog byte limit.
inline constexpr std::size_t kMcpCatalogRootLimit = 64;
inline constexpr std::size_t kMcpCatalogByteLimit = 32 * 1024;
// Each root is a flag/value pair, as are home, client-config and client-format.
inline constexpr std::size_t kMcpClientArgumentLimit = 2 * (kMcpCatalogRootLimit + 3);

// Read-only export. Does not enroll a root or edit a client.
Json local_client_setup(const fs::path& executable, const fs::path& root,
                        const fs::path& home, const std::string& client);
Json local_client_targets(const fs::path& user_home, char** environment);
Json local_client_transfer_targets(const fs::path& user_home, const fs::path& home, char** environment);
// Review/update the bundled agent guidance. A reviewed revision is required for
// writes; customized files are preserved and interrupted writes are recoverable.
Json local_agent_skill(const fs::path& executable, const std::string& client, const fs::path& location,
                       const std::string& revision = {});
// One post-activation check per agent. Only prior, intact ownership receipts
// authorize automatic writes. A client conflict never rolls back the kit.
Json refresh_managed_agent_skills(const fs::path& executable, const fs::path& user_home,
                                  char** environment, const std::string& kit_version);
fs::path local_skill_location(const std::string& client, const fs::path& user_home, char** environment);
// Parse only this agent's allowlist. The caller must resolve the command
// against the executing image every time, including a reused parse.
struct ClientAllowlist {
    fs::path command;
    std::vector<fs::path> roots;
};
ClientAllowlist parse_client_allowlist(const std::string& bytes, const fs::path& home,
                                      const std::string& client, const fs::path& config);
Json local_client_connections(const fs::path& executable, const fs::path& root,
                              const fs::path& home, Json targets);
Json local_client_connect(const fs::path& executable, const fs::path& root,
                          const fs::path& home, const std::string& client,
                          const fs::path& config, const std::string& revision);
// Review each selected file, or apply the exact reviewed revisions in order.
// A failed row preserves earlier results and leaves later files untouched.
Json local_client_connect_batch(const fs::path& executable, const fs::path& root,
                                const fs::path& home, const Json& targets, bool apply);
}
