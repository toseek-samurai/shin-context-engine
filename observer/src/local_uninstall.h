#pragma once

#include "shin/observer/io.h"

namespace shin::observer {
void sync_directory(const fs::path& path);
struct ClientRemovalReview {
    Json edits = Json::array();
    Json manual = Json::array();
};
ClientRemovalReview review_client_removal(const fs::path& user, const Json& receipt, char** environment);
void remove_reviewed_clients(const Json& edits);
void verify_removable_data(const Json& receipt, bool inspect_contents = false);
fs::path reviewed_removal_data_path(const Json& receipt, const Json& state);
void remove_owned_installation_data(const Json& receipt, StateStore& owner, Json& state);
}
