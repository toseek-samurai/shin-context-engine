#pragma once
#include <functional>
#include <map>
#include <string>

namespace shin::context {

// Only keys can predict directory entries. Row offsets are for comparing
// verified manifests and never authorize bytes from the worktree.
using SnapshotSourceNames = std::map<std::string, std::size_t>;

// Optional owner-thread work during an ordered load. The manifest is a
// candidate until the stream and its closing checks have both succeeded.
// With this hook the byte consumer may run on one joined helper.
using ReaderSourceAudit = std::function<void(const std::string& snapshot_id,
    const std::string& manifest, const SnapshotSourceNames& names)>;

} // namespace shin::context
