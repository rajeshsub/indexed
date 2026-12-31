#pragma once

#include <fcntl.h>

#include <optional>
#include <string>

namespace indexed {

// Path access that never follows a symlink, in any component. Indexed paths
// are canonical when recorded, so a symlink met on the way later means that
// somebody replaced a folder since: following it would list or delete files
// in a place the user never chose (docs/adr/0002).

// Opens the directory at `path`; O_DIRECTORY and O_CLOEXEC are added to
// `flags`. Returns -1 with errno set on failure, ELOOP when a
// component is a symlink.
int OpenDirectoryNoSymlinks(const std::string& path, int flags = O_RDONLY);

// The same, one openat per component. OpenDirectoryNoSymlinks uses it where
// the kernel has no openat2 (before 5.6); public so tests cover it on any
// kernel.
int OpenDirectoryByComponents(const std::string& path, int flags = O_RDONLY);

// Why the folder holding `path` can't be reached without following a symlink
// (or at all), or std::nullopt when it can.
std::optional<std::string> CheckParentFolder(const std::string& path);

// Removes the file or empty folder at `path` for good, through its parent
// folder opened with OpenDirectoryNoSymlinks. A symlink at `path` itself is
// removed, not followed. Returns std::nullopt on success, or the reason.
std::optional<std::string> RemovePermanently(const std::string& path);

}  // namespace indexed
