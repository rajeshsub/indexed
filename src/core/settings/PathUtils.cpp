#include "settings/PathUtils.h"

#include <fcntl.h>
#include <sys/stat.h>

#include "platform/WalkBoundary.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string_view>

namespace indexed {

namespace fs = std::filesystem;

std::string ExecutableDir() {
    std::error_code ec;
    fs::path exePath = fs::read_symlink("/proc/self/exe", ec);
    if (ec) {
        return "";
    }
    return exePath.parent_path().string();
}

bool IsPortableMode(const std::string& executableDir) {
    if (executableDir.empty()) {
        return false;
    }
    std::error_code ec;
    return fs::exists(fs::path(executableDir) / "indexed.conf", ec);
}

namespace {

std::string JoinPath(const std::string& dir, const std::string& file) {
    return (fs::path(dir) / file).string();
}

// overrideValue == "" means "XDG_* not set" -> default location under homeDir.
std::string XdgDirOrDefault(const std::string& overrideValue, const std::string& homeDir,
                            const std::string& defaultSuffix) {
    if (!overrideValue.empty()) {
        return overrideValue;
    }
    return (fs::path(homeDir) / defaultSuffix).string();
}

}  // namespace

DataDirs ResolveDataDirs(const std::string& executableDir, const XdgEnv& xdg) {
    DataDirs dirs;
    if (IsPortableMode(executableDir)) {
        dirs.configPath = JoinPath(executableDir, "indexed.conf");
        dirs.indexPath = JoinPath(executableDir, "indexed.idx");
        dirs.logPath = JoinPath(executableDir, "indexed.log");
        return dirs;
    }

    std::string configHome = XdgDirOrDefault(xdg.xdgConfigHome, xdg.home, ".config");
    std::string cacheHome = XdgDirOrDefault(xdg.xdgCacheHome, xdg.home, ".cache");
    std::string stateHome = XdgDirOrDefault(xdg.xdgStateHome, xdg.home, ".local/state");

    dirs.configPath = JoinPath(JoinPath(configHome, "indexed"), "indexed.conf");
    dirs.indexPath = JoinPath(JoinPath(cacheHome, "indexed"), "indexed.idx");
    dirs.logPath = JoinPath(JoinPath(stateHome, "indexed"), "indexed.log");
    return dirs;
}

DataDirs ResolveDataDirs() {
    XdgEnv xdg;
    const char* home = std::getenv("HOME");
    xdg.home = home != nullptr ? home : "";
    const char* configHome = std::getenv("XDG_CONFIG_HOME");
    xdg.xdgConfigHome = configHome != nullptr ? configHome : "";
    const char* cacheHome = std::getenv("XDG_CACHE_HOME");
    xdg.xdgCacheHome = cacheHome != nullptr ? cacheHome : "";
    const char* stateHome = std::getenv("XDG_STATE_HOME");
    xdg.xdgStateHome = stateHome != nullptr ? stateHome : "";
    return ResolveDataDirs(ExecutableDir(), xdg);
}

bool EnsureDirectory(const std::string& path) {
    std::error_code ec;
    if (fs::exists(path, ec)) {
        return fs::is_directory(path, ec);
    }
    return fs::create_directories(path, ec);
}

namespace {

std::string StripTrailingSlash(std::string path) {
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

// True unless a walk from `ancestor` would stop on the way down to `path`
// (a mount point, a read-only subvolume: docs/adr/0017). A directory that
// can't be statted (not there yet) is no boundary, so paths that don't exist
// collapse on their names alone.
bool WalkReaches(const std::string& ancestor, const std::string& path) {
    for (std::filesystem::path dir(path); dir.string().size() > ancestor.size();
         dir = dir.parent_path()) {
        struct statx stx{};
        const bool isDirectory =
            statx(AT_FDCWD, dir.c_str(), AT_STATX_DONT_SYNC | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT,
                  STATX_TYPE, &stx) == 0 &&
            S_ISDIR(stx.stx_mode);
        if (isDirectory && !WalkEntersPath(dir.string())) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::string CanonicalizeBestEffort(const std::string& path) {
    char* resolved = ::realpath(path.c_str(), nullptr);
    if (resolved != nullptr) {
        std::string result(resolved);
        std::free(resolved);
        return StripTrailingSlash(result);
    }
    return StripTrailingSlash(path);
}

std::vector<std::string> NormalizeRoots(const std::vector<std::string>& roots) {
    std::vector<std::string> canonical(roots.size());
    std::transform(roots.begin(), roots.end(), canonical.begin(), CanonicalizeBestEffort);
    std::sort(canonical.begin(), canonical.end());
    canonical.erase(std::unique(canonical.begin(), canonical.end()), canonical.end());
    return canonical;
}

std::vector<std::string> CollapseRedundantRoots(const std::vector<std::string>& roots) {
    const std::vector<std::string> canonical = NormalizeRoots(roots);

    std::vector<std::string> minimal;
    for (const std::string& candidate : canonical) {
        const bool absorbed =
            std::any_of(minimal.begin(), minimal.end(), [&](const std::string& kept) {
                return IsPathUnderOrEqual(candidate, kept) && WalkReaches(kept, candidate);
            });
        if (!absorbed) {
            minimal.push_back(candidate);
        }
    }
    return minimal;
}

std::string FormatFileCount(uint64_t count) {
    std::string digits = std::to_string(count);
    std::string result;
    result.reserve(digits.size() + digits.size() / 3);

    int sinceGroup = 0;
    for (auto it = digits.rbegin(); it != digits.rend(); ++it) {
        if (sinceGroup != 0 && sinceGroup % 3 == 0) {
            result.push_back(',');
        }
        result.push_back(*it);
        ++sinceGroup;
    }
    std::reverse(result.begin(), result.end());
    return result;
}

std::string FormatAge(uint64_t ageSeconds) {
    constexpr uint64_t kMinute = 60;
    constexpr uint64_t kHour = 60 * kMinute;
    constexpr uint64_t kDay = 24 * kHour;

    if (ageSeconds < kMinute) {
        return "just indexed";
    }
    if (ageSeconds < kHour) {
        return std::to_string(ageSeconds / kMinute) + " min old";
    }
    if (ageSeconds < kDay) {
        return std::to_string(ageSeconds / kHour) + " hrs old";
    }
    uint64_t days = ageSeconds / kDay;
    uint64_t hours = (ageSeconds % kDay) / kHour;
    return std::to_string(days) + " days, " + std::to_string(hours) + " hrs old";
}

std::string FormatLocationList(const std::vector<std::string>& roots) {
    std::string result;
    for (size_t i = 0; i < roots.size(); ++i) {
        std::string root = roots[i];
        if (root.size() > 1 && root.back() == '/') {
            root.pop_back();
        }
        if (i != 0) {
            result += ", ";
        }
        result += root;
    }
    return result;
}

bool IsPathUnderOrEqual(std::string_view path, std::string_view base) {
    if (path == base) {
        return true;
    }
    if (base == "/") {
        return path.size() > 1 && path.front() == '/';
    }
    return path.size() > base.size() && path.compare(0, base.size(), base) == 0 &&
           path[base.size()] == '/';
}

bool IsPathExcluded(std::string_view path, const std::vector<std::string>& excludedPaths) {
    return std::any_of(
        excludedPaths.begin(), excludedPaths.end(),
        [&](const std::string& excluded) { return IsPathUnderOrEqual(path, excluded); });
}

}  // namespace indexed
