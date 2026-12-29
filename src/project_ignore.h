#pragma once

#include "context_types.h"

namespace shin::context {

class IgnoreRules;

class ProjectExclusions {
public:
    struct Decision {
        bool git_ignored = false;
        int shin_rule = -1;
        bool excluded = false;
    };
    explicit ProjectExclusions(const fs::path& root);
    void enter_directory(const std::string& path);
    Decision decide(const std::string& path, bool directory, Decision parent) const;
    bool may_include_below(const std::string& directory, Decision decision) const;
    // Finish discovery once. The retained matcher still serves link lookups.
    ProjectIgnoreBinding finish_binding();
private:
    fs::path root_;
    std::shared_ptr<const IgnoreRules> shin_;
    std::string shin_digest_;
    struct GitRules {
        std::string digest;
        std::shared_ptr<const IgnoreRules> matcher;
    };
    std::vector<std::string> directories_;
    std::map<std::string, GitRules, std::less<>> git_rules_;
};

} // namespace shin::context
