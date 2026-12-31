#include "settings/RootsDiff.h"

#include "settings/PathUtils.h"
#include <algorithm>
#include <iterator>
#include <unordered_set>

namespace indexed {

namespace {

std::vector<std::string> Canonical(const std::vector<std::string>& paths) {
    std::vector<std::string> canonical(paths.size());
    std::transform(paths.begin(), paths.end(), canonical.begin(), CanonicalizeBestEffort);
    return canonical;
}

}  // namespace

bool RootsDiff::bothChanged() const {
    return !added.empty() && !removed.empty();
}

RootsDiff DiffRoots(const std::vector<std::string>& oldRoots,
                    const std::vector<std::string>& newRoots) {
    const std::unordered_set<std::string> oldSet(oldRoots.begin(), oldRoots.end());
    const std::unordered_set<std::string> newSet(newRoots.begin(), newRoots.end());

    RootsDiff diff;
    for (const auto& root : newRoots) {
        if (oldSet.find(root) == oldSet.end()) {
            diff.added.push_back(root);
        }
    }
    for (const auto& root : oldRoots) {
        if (newSet.find(root) == newSet.end()) {
            diff.removed.push_back(root);
        }
    }
    return diff;
}

ExclusionsDiff DiffExclusions(const std::vector<std::string>& oldExcluded,
                              const std::vector<std::string>& newExcluded,
                              const std::vector<std::string>& roots) {
    const std::vector<std::string> before = Canonical(oldExcluded);
    const std::vector<std::string> after = Canonical(newExcluded);
    const std::vector<std::string> canonicalRoots = Canonical(roots);

    ExclusionsDiff diff;
    std::copy_if(after.begin(), after.end(), std::back_inserter(diff.hidden),
                 [&](const std::string& path) { return !IsPathExcluded(path, before); });
    diff.reveals = std::any_of(before.begin(), before.end(), [&](const std::string& path) {
        return !IsPathExcluded(path, after) &&
               std::any_of(
                   canonicalRoots.begin(), canonicalRoots.end(), [&](const std::string& root) {
                       return IsPathUnderOrEqual(path, root) || IsPathUnderOrEqual(root, path);
                   });
    });
    return diff;
}

}  // namespace indexed
