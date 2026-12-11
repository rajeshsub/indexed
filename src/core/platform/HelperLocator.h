#pragma once

#include <sys/types.h>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace indexed {

// Finds the installed root helper (docs/adr/0018). pkexec runs it as root, so
// it must be a file nobody but root can change: the file and every folder
// above it owned by root and not writable by others, or by a group other
// than root's. A helper next
// to a build-tree or AppImage GUI fails that test and is never used.

enum class HelperTrust {
    kTrusted,
    kMissing,
    kNotRegularFile,  // the helper isn't a plain file, or a folder above it isn't a folder
    kNotOwnedByRoot,
    kWritableByOthers,
};

struct PathOwner {
    bool isRegularFile = false;
    bool isDirectory = false;
    uid_t uid = 0;
    gid_t gid = 0;
    mode_t mode = 0;
};

// lstat-style lookup: symlinks are reported as neither file nor folder;
// nullopt when the path doesn't exist. Injectable so tests can fake ownership.
using PathOwnerLookup = std::function<std::optional<PathOwner>(const std::string& path)>;

PathOwnerLookup LstatOwnerLookup();

// `path` must be absolute; a relative one is kMissing.
HelperTrust CheckHelperTrust(const std::string& path, const PathOwnerLookup& lookup);

// The first trusted candidate, if any.
std::optional<std::string> FindTrustedHelper(const std::vector<std::string>& candidates,
                                             const PathOwnerLookup& lookup);

// pkexec by its full path, never through PATH, where another program running
// as the user could put a fake one in front to catch the password.
inline constexpr const char* kPkexecPath = "/usr/bin/pkexec";

// {pkexec, helper} when both are trusted (CheckHelperTrust applies to pkexec
// too), otherwise empty.
std::vector<std::string> ElevationCommand(const std::vector<std::string>& helperCandidates,
                                          const PathOwnerLookup& lookup);

// Where packages install the helper: this build's own install path first,
// then /usr/libexec/indexed/indexed-helper, where the published .rpm and .deb
// put it.
std::vector<std::string> HelperInstallCandidates();

}  // namespace indexed
