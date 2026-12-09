#include "platform/WalkBoundary.h"

#include <fcntl.h>
#include <linux/btrfs.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <filesystem>

namespace indexed {

namespace {

// Never follows a symlink, never triggers an automount (an autofs or network
// path must not hang a walk, or the UI thread collapsing roots).
constexpr unsigned int kStatxFlags = AT_STATX_DONT_SYNC | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT;
constexpr unsigned int kStatxMask = STATX_TYPE | STATX_MODE;

}  // namespace

bool WalkEnters(const BoundaryFacts& facts, const std::function<bool()>& isReadOnlySubvolume) {
    if (!facts.mountRootReported) {
        return facts.sameDeviceAsParent;  // kernel < 5.8: a new device is a mount point
    }
    if (facts.isMountRoot) {
        return false;
    }
    return facts.sameDeviceAsParent || !isReadOnlySubvolume();
}

dev_t StatxDevice(const struct statx& stx) {
    return makedev(stx.stx_dev_major, stx.stx_dev_minor);
}

BoundaryFacts BoundaryFactsFor(const struct statx& dir, dev_t parentDev) {
    BoundaryFacts facts;
    facts.mountRootReported = (dir.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) != 0;
    facts.isMountRoot = (dir.stx_attributes & STATX_ATTR_MOUNT_ROOT) != 0;
    facts.sameDeviceAsParent = StatxDevice(dir) == parentDev;
    return facts;
}

bool WalkEntersChild(int parentFd, const char* name, const struct statx& dir, dev_t parentDev) {
    return WalkEnters(BoundaryFactsFor(dir, parentDev),
                      [&] { return IsReadOnlySubvolume(parentFd, name); });
}

std::optional<dev_t> DeviceIfWalkEnters(const std::string& path, dev_t parentDev) {
    struct statx dir{};
    if (statx(AT_FDCWD, path.c_str(), kStatxFlags, kStatxMask, &dir) != 0 ||
        !S_ISDIR(dir.stx_mode) || !WalkEntersChild(AT_FDCWD, path.c_str(), dir, parentDev)) {
        return std::nullopt;
    }
    return StatxDevice(dir);
}

std::optional<dev_t> DirectoryDevice(const std::string& path) {
    struct statx dir{};
    if (statx(AT_FDCWD, path.c_str(), kStatxFlags, kStatxMask, &dir) != 0 ||
        !S_ISDIR(dir.stx_mode)) {
        return std::nullopt;
    }
    return StatxDevice(dir);
}

std::optional<dev_t> DeviceIfWalkEntersPath(const std::string& path) {
    // "/a/b/" and "b" name their parent correctly too.
    std::error_code ec;
    const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
    if (ec) {
        return std::nullopt;
    }
    std::string normal = absolute.lexically_normal().string();
    while (normal.size() > 1 && normal.back() == '/') {
        normal.pop_back();
    }
    const std::optional<dev_t> parentDev =
        DirectoryDevice(std::filesystem::path(normal).parent_path().string());
    if (!parentDev) {
        return std::nullopt;
    }
    return DeviceIfWalkEnters(path, *parentDev);
}

bool WalkEntersPath(const std::string& path) {
    return DeviceIfWalkEntersPath(path).has_value();
}

std::optional<dev_t> WalkDeviceStack::ParentOf(int depth) const {
    if (depth < 0 || static_cast<size_t>(depth) >= devices_.size()) {
        return std::nullopt;
    }
    return devices_[static_cast<size_t>(depth)];
}

void WalkDeviceStack::Entered(int depth, dev_t dev) {
    devices_.resize(static_cast<size_t>(depth) + 1);
    devices_.push_back(dev);
}

bool IsReadOnlySubvolume(int parentFd, const char* name) {
    // Only reached for a subvolume root on the same mount: never a mount
    // point, so opening it triggers no automount.
    const int fd = openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    __u64 flags = 0;
    // Fails (ENOTTY/EINVAL) for anything that is not a btrfs subvolume root.
    const bool readOnly =
        ioctl(fd, BTRFS_IOC_SUBVOL_GETFLAGS, &flags) == 0 && (flags & BTRFS_SUBVOL_RDONLY) != 0;
    close(fd);
    return readOnly;
}

}  // namespace indexed
