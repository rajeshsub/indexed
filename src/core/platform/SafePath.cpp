#include "platform/SafePath.h"

#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <system_error>

namespace indexed {

namespace {

struct ParentAndName {
    std::string parent;
    std::string name;
};

ParentAndName SplitPath(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return {".", path};
    }
    return {slash == 0 ? "/" : path.substr(0, slash), path.substr(slash + 1)};
}

std::string Reason(int error) {
    if (error == ELOOP) {
        return "its folder was replaced by a link";
    }
    return std::generic_category().message(error);
}

}  // namespace

int OpenDirectoryByComponents(const std::string& path, int flags) {
    const int openFlags = flags | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    const bool absolute = !path.empty() && path.front() == '/';
    int dirFd = open(absolute ? "/" : ".", O_PATH | O_DIRECTORY | O_CLOEXEC);
    size_t start = 0;
    while (dirFd >= 0) {
        start = path.find_first_not_of('/', start);
        if (start == std::string::npos) {
            break;
        }
        const size_t end = path.find('/', start);
        const std::string name = path.substr(start, end - start);
        const int next = openat(dirFd, name.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int error = errno;
        struct stat st{};
        if (next < 0 && error == ENOTDIR &&
            fstatat(dirFd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode)) {
            error = ELOOP;  // what openat2 reports for it
        }
        close(dirFd);
        dirFd = next;
        errno = error;
        start = end;
    }
    if (dirFd < 0) {
        return -1;
    }
    const int fd = openat(dirFd, ".", openFlags);
    const int error = errno;
    close(dirFd);
    errno = error;
    return fd;
}

int OpenDirectoryNoSymlinks(const std::string& path, int flags) {
    struct open_how how{};
    // Not O_NOFOLLOW: with it, a link at the end is reported as ENOTDIR.
    how.flags = static_cast<__u64>(flags | O_DIRECTORY | O_CLOEXEC);
    how.resolve = RESOLVE_NO_SYMLINKS;
    const long fd = syscall(SYS_openat2, AT_FDCWD, path.c_str(), &how, sizeof(how));
    // EPERM: a sandbox's syscall filter that predates openat2.
    if (fd < 0 && (errno == ENOSYS || errno == EPERM)) {
        return OpenDirectoryByComponents(path, flags);
    }
    return static_cast<int>(fd);
}

std::optional<std::string> CheckParentFolder(const std::string& path) {
    const int fd = OpenDirectoryNoSymlinks(SplitPath(path).parent, O_PATH);
    if (fd < 0) {
        return Reason(errno);
    }
    close(fd);
    return std::nullopt;
}

std::optional<std::string> RemovePermanently(const std::string& path) {
    const ParentAndName split = SplitPath(path);
    const int parentFd = OpenDirectoryNoSymlinks(split.parent, O_PATH);
    if (parentFd < 0) {
        return Reason(errno);
    }
    struct stat st{};
    int error = 0;
    if (fstatat(parentFd, split.name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 ||
        unlinkat(parentFd, split.name.c_str(), S_ISDIR(st.st_mode) ? AT_REMOVEDIR : 0) != 0) {
        error = errno;
    }
    close(parentFd);
    if (error != 0) {
        return Reason(error);
    }
    return std::nullopt;
}

}  // namespace indexed
