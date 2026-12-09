#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace indexed {

// Resolves the directory containing the running executable via
// readlink("/proc/self/exe", ...). Returns "" if the symlink can't be
// resolved (e.g. unsupported platform) -- callers fall back to XDG paths.
std::string ExecutableDir();

// XDG_* overrides + home directory, passed explicitly (rather than read via
// getenv) so ResolveDataDirs is hermetically testable. An empty override
// string means "not set" -> fall back to the XDG-default location under
// homeDir (e.g. xdgConfigHome == "" -> homeDir + "/.config").
struct XdgEnv {
    std::string home;
    std::string xdgConfigHome;
    std::string xdgCacheHome;
    std::string xdgStateHome;
};

struct DataDirs {
    std::string configPath;  // .../indexed.conf
    std::string indexPath;   // .../indexed.idx
    std::string logPath;     // .../indexed.log
};

// True if `indexed.conf` sits directly inside executableDir -- the portable-
// mode trigger (indexed-plan.md §11): when true, config/index/log all live
// beside the binary instead of under XDG dirs.
bool IsPortableMode(const std::string& executableDir);

// Core, hermetic resolution logic (§11 table). Prefer this overload in tests.
DataDirs ResolveDataDirs(const std::string& executableDir, const XdgEnv& xdg);

// Convenience overload for real use: resolves executableDir via
// ExecutableDir() and reads the real HOME/XDG_* environment variables.
DataDirs ResolveDataDirs();

// Creates `path` (and any missing parent directories) if it doesn't already
// exist. Returns true if the directory exists on return (already existed, or
// was just created); false on a genuine failure (e.g. a file already occupies
// that path). Never throws.
bool EnsureDirectory(const std::string& path);

// Resolves `path` to a canonical absolute form via realpath() when possible
// (indexed-plan.md §7.1: "compare on canonical absolute paths"). When the
// path does not resolve (e.g. does not exist yet), falls back to a
// trailing-slash-stripped copy of the input so callers can still compare
// consistently. A bare "/" is returned unchanged.
std::string CanonicalizeBestEffort(const std::string& path);

// The user's selection as stored: each entry canonicalized
// (CanonicalizeBestEffort), sorted ascending for stable display, exact
// duplicates dropped. Nested entries are kept: whether one is redundant
// depends on what is mounted when the roots are used (docs/adr/0017).
std::vector<std::string> NormalizeRoots(const std::vector<std::string>& roots);

// The roots to walk and monitor, worked out when they are used: NormalizeRoots,
// then drops any entry that is equal to or nested under another kept entry
// (whole-path-component containment, so "/home/user" does not absorb
// "/home/userfoo") and that the other's walk reaches. One on another mount,
// like a separate /home under /, is kept and walked on its own, so nothing is
// indexed twice and nothing is missed (indexed-plan.md §7.1, §18,
// docs/adr/0017). Paths that don't exist collapse on their names alone.
// Statxes the paths, so call it off the UI thread.
std::vector<std::string> CollapseRedundantRoots(const std::vector<std::string>& roots);

// True if `path` is `base` itself or lies beneath it, compared on whole path
// components: "/home/user/a" is under "/home/user", "/home/userfoo" is not,
// and every absolute path is under "/". Both must be absolute and
// trailing-slash-stripped (CanonicalizeBestEffort output). The one rule the
// scanner, the live monitors and the live-event filter all use for roots and
// exclusions, so what gets indexed and what gets watched never disagree.
bool IsPathUnderOrEqual(std::string_view path, std::string_view base);

// True if `path` is under or equal to any entry of `excludedPaths` (each
// already canonical, as above).
bool IsPathExcluded(std::string_view path, const std::vector<std::string>& excludedPaths);

// Formats with thousands separators, e.g. 1234567 -> "1,234,567".
std::string FormatFileCount(uint64_t count);

// "just indexed" (< 60s) / "N min old" / "N hrs old" / "N days, N hrs old".
std::string FormatAge(uint64_t ageSeconds);

// Joins roots for display (", "-separated), stripping each entry's trailing
// '/' (a bare "/" is left alone).
std::string FormatLocationList(const std::vector<std::string>& roots);

}  // namespace indexed
