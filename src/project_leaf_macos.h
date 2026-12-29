#pragma once

// This file is only included by the macOS automatic inventory reader.
#include "context_types.h"
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <fcntl.h>
#include <limits.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace shin::context::apfs {

inline std::optional<dev_t> local_device(const std::filesystem::path& root) {
    struct statfs volume{};
    struct stat state{};
    if (::statfs(root.c_str(), &volume) || !(volume.f_flags & MNT_LOCAL) ||
        std::strcmp(volume.f_fstypename, "apfs") || ::lstat(root.c_str(), &state) || !S_ISDIR(state.st_mode))
        return {};
    return state.st_dev;
}

// getattrlist returns fixed attributes in bitmap order with four-byte
// alignment. Require every field, including the extended generation count.
// A volume or OS without this contract uses ordinary enumeration.
inline constexpr auto flags = FSOPT_NOFOLLOW | FSOPT_NOFOLLOW_ANY |
                              FSOPT_PACK_INVAL_ATTRS | FSOPT_ATTR_CMN_EXTENDED;
#pragma pack(push, 4)
struct DirectoryState {
    std::uint32_t length;
    attribute_set_t fields;
    dev_t device;
    std::uint32_t type;
    timespec modified, changed;
    std::uint32_t generation;
    std::uint64_t file;
    std::uint32_t count;

    bool read(const std::filesystem::path& path, dev_t expected_device) {
        attrlist request{};
        request.bitmapcount = ATTR_BIT_MAP_COUNT;
        request.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE |
            ATTR_CMN_MODTIME | ATTR_CMN_CHGTIME | ATTR_CMN_GEN_COUNT | ATTR_CMN_FILEID;
        request.dirattr = ATTR_DIR_ENTRYCOUNT;
        return ::getattrlist(path.c_str(), &request, this, sizeof *this, flags) == 0 &&
            length == sizeof *this && fields.commonattr == request.commonattr &&
            fields.dirattr == request.dirattr && device == expected_device && type == VDIR && generation != 0;
    }
};

// ATTR_CMN_RETURNED_ATTRS and ATTR_CMN_ERROR are first. Common
// attributes use four-byte packing, followed by the type-specific value.
struct Common {
    std::uint32_t length;
    attribute_set_t fields;
    std::uint32_t error;
    attrreference_t name;
    dev_t device;
    std::uint32_t type;
    timespec modified, changed;
    std::uint32_t flags;
    std::uint64_t file;
};
#pragma pack(pop)

inline attrlist entry_attributes() {
    attrlist request{};
    request.bitmapcount = ATTR_BIT_MAP_COUNT;
    request.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_ERROR | ATTR_CMN_NAME | ATTR_CMN_DEVID |
        ATTR_CMN_OBJTYPE | ATTR_CMN_MODTIME | ATTR_CMN_CHGTIME | ATTR_CMN_FLAGS | ATTR_CMN_FILEID;
    request.dirattr = ATTR_DIR_MOUNTSTATUS;
    request.fileattr = ATTR_FILE_DATALENGTH;
    return request;
}

struct Entry {
    std::string name;
    bool directory = false;
    FileMetadata file;
};

inline std::size_t decode(std::span<const char> buffer, dev_t device, Entry& entry) {
    Common row;
    if (buffer.size() < sizeof row) return 0;
    std::memcpy(&row, buffer.data(), sizeof row);
    const auto request = entry_attributes();
    if (row.length < sizeof row || row.length > buffer.size() ||
        row.fields.commonattr != request.commonattr || row.error || row.device != device ||
        (row.flags & SF_FIRMLINK) || row.name.attr_dataoffset < 0 || row.name.attr_length < 2) return 0;
    const auto offset = offsetof(Common, name) + static_cast<std::size_t>(row.name.attr_dataoffset);
    if (offset > row.length || row.name.attr_length > row.length - offset) return 0;
    const auto* value = buffer.data() + sizeof row;
    if (row.type == VREG && row.fields.fileattr == request.fileattr && offset >= sizeof row + sizeof(off_t)) {
        off_t bytes;
        std::memcpy(&bytes, value, sizeof bytes);
        if (bytes < 0) return 0;
        const auto ticks = [](timespec stamp) {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::seconds(stamp.tv_sec)).count() + stamp.tv_nsec;
        };
        entry.file = {static_cast<std::uintmax_t>(bytes), ticks(row.modified), ticks(row.changed),
                      static_cast<std::uint64_t>(row.device), row.file};
    } else if (row.type == VDIR && row.fields.dirattr == request.dirattr && offset >= sizeof row + sizeof(std::uint32_t)) {
        std::uint32_t mount;
        std::memcpy(&mount, value, sizeof mount);
        if (mount) return 0;
    } else return 0;
    entry.directory = row.type == VDIR;
    const auto* bytes = buffer.data() + offset;
    const std::string_view name(bytes, row.name.attr_length - 1);
    if (bytes[name.size()] || name.find('\0') != name.npos || name.find('/') != name.npos ||
        name == "." || name == "..") return 0;
    entry.name = name;
    return row.length;
}

// A lookup by an old spelling can succeed after a case-only rename.
// Match the actual name, even when all identity fields are unchanged.
inline bool named_entry(const std::string& absolute, std::string_view name, dev_t device, Entry& entry) {
    std::array<char, sizeof(Common) + 1032> buffer;
    auto request = entry_attributes();
    return !::getattrlist(absolute.c_str(), &request, buffer.data(), buffer.size(), flags) &&
           decode(buffer, device, entry) && entry.name == name;
}

// Bulk records have eight-byte aligned starts. Require a complete response,
// exactly the advertised count, unique names, and the trailing EOF.
inline bool enumerate(const std::filesystem::path& directory, const DirectoryState& before,
                      std::vector<Entry>& entries, const std::function<void()>& checkpoint) {
    struct Directory {
        int fd;
        ~Directory() { if (fd >= 0) ::close(fd); }
    } opened{::open(directory.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW_ANY)};
    struct stat st{};
    if (opened.fd < 0 || ::fstat(opened.fd, &st) || st.st_dev != before.device || st.st_ino != before.file)
        return false;
    auto request = entry_attributes();
    alignas(8) std::array<char, 32768> buffer;
    entries.clear();
    for (;;) {
        const int count = ::getattrlistbulk(opened.fd, &request, buffer.data(), buffer.size(), FSOPT_PACK_INVAL_ATTRS);
        if (!count) break;
        if (count < 0 || static_cast<std::size_t>(count) > before.count - entries.size()) return false;
        auto page = std::span<const char>(buffer);
        for (int i = 0; i < count; ++i) {
            if (checkpoint && entries.size() % 64 == 0) checkpoint();
            const auto length = decode(page, before.device, entries.emplace_back());
            if (!length || length % 8) return false;
            page = page.subspan(length);
        }
    }
    if (entries.size() != before.count) return false;
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.name < b.name; });
    for (std::size_t i = 1; i < entries.size(); ++i)
        if (entries[i - 1].name == entries[i].name) return false;
    return true;
}

// A second, independent observation for a run of sorted source paths.
// Only a directory containing exactly these regular files can supply the
// closing stamps. Never carry entries over from the classification pass.
class ClosingStamps {
public:
    static constexpr std::size_t minimum = 128;

    ClosingStamps(const std::filesystem::path& root, std::span<const std::string> paths)
        : root_(root), remaining_(paths) {}

    std::optional<FileMetadata> next(const std::string& path) {
        if (remaining_.empty() || remaining_.front() != path) {
            remaining_ = {};
            return {};
        }
        if (index_ == count_) {
            index_ = 0;
            if (!refill()) entries_.clear();
        }
        remaining_ = remaining_.subspan(1);
        const auto pos = index_++;
        if (entries_.empty()) return {};
        return entries_[pos].file;
    }

private:
    const std::filesystem::path& root_;
    std::span<const std::string> remaining_;
    std::vector<Entry> entries_;
    std::size_t index_ = 0, count_ = 0;

    bool refill() {
        count_ = 1;
        if (remaining_.size() < minimum) return false;
        const std::string_view first = remaining_.front();
        const auto slash = first.rfind('/');
        const auto prefix = first.substr(0, slash == first.npos ? 0 : slash + 1);
        if (!remaining_[minimum - 1].starts_with(prefix)) return false;
        while (count_ < remaining_.size() && remaining_[count_].starts_with(prefix) &&
               remaining_[count_].find('/', prefix.size()) == std::string::npos) ++count_;
        if (count_ < minimum || count_ > 32768) return false;

        const auto device = local_device(root_);
        if (!device) return false;
        const auto dir = prefix.empty() ? root_ : root_ / first.substr(0, slash);
        DirectoryState before{}, after{};
        if (!before.read(dir, *device) || before.count != count_ ||
            ::faccessat(AT_FDCWD, dir.c_str(), R_OK | X_OK, AT_EACCESS)) return false;
        entries_.reserve(count_);
        if (!enumerate(dir, before, entries_, {}) || !after.read(dir, *device) ||
            std::memcmp(&before, &after, sizeof before) != 0) return false;
        for (std::size_t i = 0; i < count_; ++i) {
            const std::string_view expected = remaining_[i];
            if (entries_[i].directory || entries_[i].name != expected.substr(prefix.size()) ||
                root_.native().size() + 1 + expected.size() >= PATH_MAX) return false;
        }
        return true;
    }
};
} // namespace shin::context::apfs
