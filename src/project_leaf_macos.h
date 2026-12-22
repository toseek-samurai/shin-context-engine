#pragma once

// This file is only included by the macOS automatic inventory reader.
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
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
#pragma pack(pop)

// Looking up a previous spelling can succeed after a case-only rename.
// Match the actual directory entry, without following any symlink.
inline bool regular_file_named(const std::string& path, std::string_view name) {
    struct Response {
        std::uint32_t length;
        attribute_set_t fields;
        attrreference_t ref;
        std::uint32_t type;
        char text[1024];
    } value{};
    attrlist request{};
    request.bitmapcount = ATTR_BIT_MAP_COUNT;
    request.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE;
    if (::getattrlist(path.c_str(), &request, &value, sizeof value, flags) ||
        value.length > sizeof value || value.length < offsetof(Response, text) ||
        value.fields.commonattr != request.commonattr || value.type != VREG ||
        value.ref.attr_dataoffset < 0 || value.ref.attr_length != name.size() + 1) return false;
    const auto offset = offsetof(Response, ref) + static_cast<std::size_t>(value.ref.attr_dataoffset);
    if (offset < offsetof(Response, text) || offset > value.length ||
        value.ref.attr_length > value.length - offset) return false;
    const auto* bytes = reinterpret_cast<const char*>(&value) + offset;
    return bytes[name.size()] == '\0' && std::string_view(bytes, name.size()) == name;
}
} // namespace shin::context::apfs
