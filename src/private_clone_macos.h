#pragma once

#include <cstdlib>
#include <fcntl.h>
#include <limits.h>
#include <string>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <unistd.h>

namespace shin::context {

// Return an unlinked descriptor owned by the caller. An unsupported clone
// leaves the ordinary copy path available. After creation, fail closed on
// an unsafe handoff. The caller must still check identity and contents.
template<class Fail>
int private_reader_clone(int source, Fail fail) {
    char path[PATH_MAX];
    const auto length = ::confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof(path));
    if (!length || length > sizeof(path)) return -1;
    const auto name = "shin-reader-" + std::to_string(::arc4random()) + "-" + std::to_string(::arc4random());
    const int directory = ::open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory < 0) return -1;
    struct stat parent{};
    if (::fstat(directory, &parent) || parent.st_uid != ::geteuid() || (parent.st_mode & 077) != 0 ||
        ::fclonefileat(source, directory, name.c_str(), CLONE_NOOWNERCOPY)) {
        ::close(directory);
        return -1;
    }
    const int copy = ::openat(directory, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_EXLOCK);
    const bool removed = ::unlinkat(directory, name.c_str(), 0) == 0;
    ::close(directory);
    if (!removed || copy < 0) {
        if (copy >= 0) ::close(copy);
        fail();
        return -1;
    }
    return copy;
}

} // namespace shin::context
