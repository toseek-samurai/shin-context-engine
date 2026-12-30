#pragma once

#include "shin/observer/local_project.h"
#include "context_types.h"
#include <map>
#include <mutex>
#include <set>

namespace shin::context { class ProjectFileClassifications; struct WorktreeInventory; }

namespace shin::observer {

// Lives exactly as long as the resident's immutable base. Only note() runs
// on native callbacks. No event grants membership or access to a file.
class LocalEditIndex {
public:
    static constexpr int max_edits = 8;
    // The complete inventory and the optional small edit set prove
    // different things. Neither digest sends a path list to the reader.
    static constexpr std::string_view content_tag = "files:";
    static constexpr std::size_t max_proof_bytes = content_tag.size() + 64 + 1 + 64;
    static bool valid_proof(std::string_view proof);
    static std::string content_proof(const shin::context::WorktreeInventory& inventory,
                                     std::string_view journal = {});
    static bool token(std::string_view value) {
        return value.size() == 32 && value.starts_with("edit-v1:") &&
            value.find_first_not_of("0123456789abcdef", 8) == value.npos;
    }
    void note(const fs::path& relative, bool directory);
    struct Selection {
        std::string path, hash, snapshot;
        shin::context::FileMetadata metadata;
        Json source;
        bool scoped = false;
    };
    struct Observation {
        std::string_view base, inventory, edits;
        std::uint64_t epoch;
    };
    using Bindings = std::map<std::string, const Json*>;
    std::optional<Selection> select(const LocalProjectRequest& request, const Config& config,
        const Bindings& sources, const Observation& observed);
    void verify(const shin::context::RuntimeOptions& options, const Observation& observed,
                const Selection& selected, const std::function<void()>& progress = {},
                shin::context::ProjectFileClassifications* classifications = nullptr) const;
private:
    std::mutex mutex_;
    bool uncertain_ = false;
    std::set<std::string> hints_;
    std::size_t bytes_ = 0;
    // Reader thread only. Never retain project text or a graph of stale edges.
    struct Definition { std::string name; int first, last; };
    struct Segment {
        std::string digest;
        std::vector<Definition> definitions;
    };
    std::map<std::string, Segment> segments_;
    const std::vector<Definition>& definitions(const std::string& path, const std::string& content);
};

} // namespace shin::observer
