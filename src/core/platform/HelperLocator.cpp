#include "platform/HelperLocator.h"

#include <sys/stat.h>

#include <algorithm>
#include <filesystem>

namespace indexed {

namespace {

constexpr const char* kPackageHelperPath = "/usr/libexec/indexed/indexed-helper";

// Root-owned, not writable by others, and group-writable only for group root.
// The sticky bit doesn't help: anyone could still create a file there.
HelperTrust CheckOwner(const PathOwner& owner) {
    if (owner.uid != 0) {
        return HelperTrust::kNotOwnedByRoot;
    }
    const bool otherGroupCanWrite = (owner.mode & S_IWGRP) != 0 && owner.gid != 0;
    if ((owner.mode & S_IWOTH) != 0 || otherGroupCanWrite) {
        return HelperTrust::kWritableByOthers;
    }
    return HelperTrust::kTrusted;
}

}  // namespace

PathOwnerLookup LstatOwnerLookup() {
    return [](const std::string& path) -> std::optional<PathOwner> {
        struct stat st{};
        if (lstat(path.c_str(), &st) != 0) {
            return std::nullopt;
        }
        PathOwner owner;
        owner.isRegularFile = S_ISREG(st.st_mode);
        owner.isDirectory = S_ISDIR(st.st_mode);
        owner.uid = st.st_uid;
        owner.gid = st.st_gid;
        owner.mode = st.st_mode;
        return owner;
    };
}

HelperTrust CheckHelperTrust(const std::string& path, const PathOwnerLookup& lookup) {
    const std::filesystem::path helper(path);
    if (!helper.is_absolute()) {
        return HelperTrust::kMissing;
    }
    const std::optional<PathOwner> file = lookup(helper.string());
    if (!file) {
        return HelperTrust::kMissing;
    }
    if (!file->isRegularFile) {
        return HelperTrust::kNotRegularFile;
    }
    if (const HelperTrust trust = CheckOwner(*file); trust != HelperTrust::kTrusted) {
        return trust;
    }
    for (std::filesystem::path dir = helper.parent_path();; dir = dir.parent_path()) {
        const std::optional<PathOwner> folder = lookup(dir.string());
        if (!folder) {
            return HelperTrust::kMissing;
        }
        if (!folder->isDirectory) {
            return HelperTrust::kNotRegularFile;
        }
        if (const HelperTrust trust = CheckOwner(*folder); trust != HelperTrust::kTrusted) {
            return trust;
        }
        if (dir == dir.root_path()) {
            return HelperTrust::kTrusted;
        }
    }
}

std::optional<std::string> FindTrustedHelper(const std::vector<std::string>& candidates,
                                             const PathOwnerLookup& lookup) {
    const auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto& path) {
        return CheckHelperTrust(path, lookup) == HelperTrust::kTrusted;
    });
    if (found == candidates.end()) {
        return std::nullopt;
    }
    return *found;
}

std::vector<std::string> ElevationCommand(const std::vector<std::string>& helperCandidates,
                                          const PathOwnerLookup& lookup) {
    if (CheckHelperTrust(kPkexecPath, lookup) != HelperTrust::kTrusted) {
        return {};
    }
    const std::optional<std::string> helper = FindTrustedHelper(helperCandidates, lookup);
    if (!helper) {
        return {};
    }
    return {kPkexecPath, *helper};
}

std::vector<std::string> HelperInstallCandidates() {
    std::vector<std::string> candidates{INDEXED_HELPER_INSTALL_PATH};
    if (candidates.front() != kPackageHelperPath) {
        candidates.emplace_back(kPackageHelperPath);
    }
    return candidates;
}

}  // namespace indexed
