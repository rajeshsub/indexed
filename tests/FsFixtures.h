#pragma once

// Real-filesystem fixtures for the walk-boundary tests (docs/adr/0017):
// btrfs subvolumes, created without privilege where the build directory is on
// btrfs, and mounts made inside a private user and mount namespace.

#include <fcntl.h>
#include <gtest/gtest.h>
#include <linux/btrfs.h>
#include <linux/magic.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace indexed::testing {

// Exit code of a namespace child that could not set itself up.
inline constexpr int kNamespaceUnavailable = 77;

inline std::string MakeScratchDir(const std::string& parent, const char* prefix) {
    std::string tmpl = parent + "/" + prefix + "_XXXXXX";
    std::vector<char> buffer(tmpl.begin(), tmpl.end());
    buffer.push_back('\0');
    const char* made = mkdtemp(buffer.data());
    return made != nullptr ? std::string(made) : std::string();
}

// A fresh directory under the system temp directory, removed with all it
// holds when the test ends, however it ends. Path() is empty if it could not
// be made.
class ScratchDir {
public:
    explicit ScratchDir(const char* prefix)
        : path_(MakeScratchDir(std::filesystem::temp_directory_path().string(), prefix)) {}
    ~ScratchDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }
    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;

    const std::string& Path() const { return path_; }

private:
    std::string path_;
};

inline bool IsOnBtrfs(const std::string& path) {
    struct statfs fs{};
    return statfs(path.c_str(), &fs) == 0 && fs.f_type == BTRFS_SUPER_MAGIC;
}

// Creates the btrfs subvolume `path` (its parent must exist). Unprivileged.
inline bool CreateSubvolume(const std::string& path) {
    const std::filesystem::path target(path);
    const int parentFd = open(target.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parentFd < 0) {
        return false;
    }
    struct btrfs_ioctl_vol_args args{};
    const std::string name = target.filename().string();
    std::strncpy(args.name, name.c_str(), BTRFS_PATH_NAME_MAX);
    const bool made = ioctl(parentFd, BTRFS_IOC_SUBVOL_CREATE, &args) == 0;
    close(parentFd);
    return made;
}

// Sets or clears a subvolume's read-only flag. Unprivileged for its owner.
inline bool SetSubvolumeReadOnly(const std::string& path, bool readOnly) {
    const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    __u64 flags = readOnly ? BTRFS_SUBVOL_RDONLY : 0;
    const bool set = ioctl(fd, BTRFS_IOC_SUBVOL_SETFLAGS, &flags) == 0;
    close(fd);
    return set;
}

// A scratch directory on btrfs (next to the test binary, in the build tree),
// or empty where that is not btrfs. Subvolumes made through it are made
// writable again and removed with it.
class BtrfsScratch {
public:
    BtrfsScratch() {
        std::error_code ec;
        const std::string parent =
            std::filesystem::read_symlink("/proc/self/exe", ec).parent_path().string();
        if (IsOnBtrfs(parent)) {
            path_ = MakeScratchDir(parent, "walkboundary_btrfs");
        }
    }
    ~BtrfsScratch() {
        for (const std::string& subvolume : subvolumes_) {
            SetSubvolumeReadOnly(subvolume, false);
        }
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }
    BtrfsScratch(const BtrfsScratch&) = delete;
    BtrfsScratch& operator=(const BtrfsScratch&) = delete;

    const std::string& Path() const { return path_; }

    bool MakeSubvolume(const std::string& path) {
        if (!CreateSubvolume(path)) {
            return false;
        }
        subvolumes_.push_back(path);
        return true;
    }

private:
    std::string path_;
    std::vector<std::string> subvolumes_;
};

// Writes `text` to a /proc file, as a user namespace's setup needs.
inline bool WriteProcFile(const char* path, const std::string& text) {
    std::ofstream out(path);
    out << text;
    out.flush();
    return static_cast<bool>(out);
}

// How many threads this process runs.
inline size_t ThreadCount() {
    std::error_code ec;
    size_t count = 0;
    for (std::filesystem::directory_iterator it("/proc/self/task", ec), end; !ec && it != end;
         it.increment(ec)) {
        ++count;
    }
    return count;
}

// Runs `body` in a forked child, root in a new user namespace mapped to the
// caller's ids, and in a private mount namespace too when `flags` has
// CLONE_NEWNS (mounts made there never reach the host). Returns the body's
// exit code, or kNamespaceUnavailable when the kernel refuses the namespace.
//
// The fork is only safe while this process runs one thread: a lock another
// thread holds at the fork would stay held in the child forever. ctest runs
// each test in its own process, so this holds; a caller with threads still
// running fails here instead of risking a hang. A thread just joined can
// stay listed for a moment, so the count is given a second to settle.
//
// remove_all crosses mount points: a folder holding a mount made in `body`
// must not be removed in `body` while the mount is up, or the mount's source
// goes with it.
inline int RunInUserNamespace(int flags, const std::function<int()>& body) {
    size_t threads = ThreadCount();
    for (int wait = 0; threads != 1 && wait < 100; ++wait) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        threads = ThreadCount();
    }
    if (threads != 1) {
        ADD_FAILURE() << "fork with " << threads << " threads running";
        return -1;
    }
    const uid_t uid = getuid();
    const gid_t gid = getgid();
    const pid_t child = fork();
    if (child < 0) {
        return kNamespaceUnavailable;
    }
    if (child == 0) {
        if (unshare(CLONE_NEWUSER | flags) != 0 || !WriteProcFile("/proc/self/setgroups", "deny") ||
            !WriteProcFile("/proc/self/uid_map", "0 " + std::to_string(uid) + " 1") ||
            !WriteProcFile("/proc/self/gid_map", "0 " + std::to_string(gid) + " 1") ||
            ((flags & CLONE_NEWNS) != 0 &&
             mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0)) {
            _exit(kNamespaceUnavailable);
        }
        // Nothing may unwind out of the child: gtest would catch it and run
        // on, in the child, as root of the namespace.
        int code = 1;
        try {
            code = body();
        } catch (...) {
            code = 1;
        }
        _exit(code);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

// RunInUserNamespace with a private mount namespace.
inline int RunWithPrivateMounts(const std::function<int()>& body) {
    return RunInUserNamespace(CLONE_NEWNS, body);
}

inline bool BindMount(const std::string& source, const std::string& target) {
    return mount(source.c_str(), target.c_str(), nullptr, MS_BIND, nullptr) == 0;
}

inline bool MountTmpfs(const std::string& target) {
    return mount("tmpfs", target.c_str(), "tmpfs", 0, nullptr) == 0;
}

}  // namespace indexed::testing
