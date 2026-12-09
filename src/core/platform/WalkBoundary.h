#pragma once

#include <sys/stat.h>
#include <sys/types.h>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace indexed {

// Where a directory walk stops (docs/adr/0017). The scanner, the inotify
// watcher and the live walk of a folder moved in all use this one rule, so
// what is indexed and what is watched never disagree.
//
// A walk lists every directory it reaches, but enters one only when it is
// part of the same mount and is not a read-only btrfs subvolume:
// - a mount point (another filesystem, a bind mount) is not entered: it is a
//   root of its own if the user selected it;
// - a btrfs subvolume (its own st_dev, same mount) is entered: to the user it
//   is a folder;
// - a read-only subvolume (a snapper or btrbk snapshot) is not entered: it
//   would add one copy of every file per snapshot.
// A kernel older than 5.8 does not report mount points (STATX_ATTR_MOUNT_ROOT);
// there a change of st_dev is treated as a mount point, as before.

// What is known about a directory, for the rule below.
struct BoundaryFacts {
    bool mountRootReported = false;  // the kernel reports STATX_ATTR_MOUNT_ROOT
    bool isMountRoot = false;
    bool sameDeviceAsParent = true;
};

// The rule. `isReadOnlySubvolume` is asked only for a directory on the same
// mount with a device of its own (a btrfs subvolume).
bool WalkEnters(const BoundaryFacts& facts, const std::function<bool()>& isReadOnlySubvolume);

// Facts from a completed statx of the directory and its parent's device.
BoundaryFacts BoundaryFactsFor(const struct statx& dir, dev_t parentDev);

// Device number of a completed statx.
dev_t StatxDevice(const struct statx& stx);

// The rule for `name` in the open directory `parentFd` (or a path, with
// AT_FDCWD), already statted into `dir`; `parentDev` is the parent's device.
bool WalkEntersChild(int parentFd, const char* name, const struct statx& dir, dev_t parentDev);

// The rule for the directory at `path`, during a walk that already knows its
// parent's device: one statx, of the directory only. Returns the directory's
// device (what its own children are compared with) when the walk enters it;
// nullopt when it does not, or when `path` is not a directory that can be
// statted.
std::optional<dev_t> DeviceIfWalkEnters(const std::string& path, dev_t parentDev);

// The device of the directory at `path`, where a walk starts; nullopt when it
// is not a directory that can be statted.
std::optional<dev_t> DirectoryDevice(const std::string& path);

// The rule for the directory at `path` with no walk around it: its parent is
// statted too. Returns the directory's device when a walk enters it; nullopt
// when it does not, or when `path` is not a directory that can be statted.
std::optional<dev_t> DeviceIfWalkEntersPath(const std::string& path);

// DeviceIfWalkEntersPath, when only the answer is needed.
bool WalkEntersPath(const std::string& path);

// The devices of the directories a depth-first walk is inside, so it statxes
// each directory once: Entered(d, dev) records the directory entered at depth
// d (0 for a child of the start), ParentOf(d) is the device of the parent of
// an entry at depth d. A walk that went down into a directory it never
// Entered gets nullopt, and must not enter anything there.
class WalkDeviceStack {
public:
    explicit WalkDeviceStack(dev_t startDev) : devices_{startDev} {}

    std::optional<dev_t> ParentOf(int depth) const;
    void Entered(int depth, dev_t dev);

private:
    std::vector<dev_t> devices_;
};

// True for a read-only btrfs subvolume. False for anything else, including a
// directory that cannot be opened.
bool IsReadOnlySubvolume(int parentFd, const char* name);

}  // namespace indexed
