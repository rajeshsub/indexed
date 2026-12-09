#include "indexer/MonitorScope.h"

#include "settings/PathUtils.h"
#include <algorithm>

namespace indexed {

MonitorScope MakeMonitorScope(const ScanOptions& options) {
    MonitorScope scope;
    scope.roots = CollapseRedundantRoots(options.rootPaths);
    scope.excludedPaths.reserve(options.excludedPaths.size());
    for (const std::string& excluded : options.excludedPaths) {
        scope.excludedPaths.push_back(CanonicalizeBestEffort(excluded));
    }
    return scope;
}

bool IsInScope(const MonitorScope& scope, std::string_view path) {
    const bool underRoot =
        std::any_of(scope.roots.begin(), scope.roots.end(),
                    [&](const std::string& root) { return IsPathUnderOrEqual(path, root); });
    return underRoot && !IsPathExcluded(path, scope.excludedPaths);
}

std::optional<FileChangeEvent> ScopeEvent(const FileChangeEvent& event, const MonitorScope& scope) {
    const bool newInScope = IsInScope(scope, event.path);
    if (event.type != FileChangeType::Renamed) {
        return newInScope ? std::optional<FileChangeEvent>(event) : std::nullopt;
    }
    const bool oldInScope = IsInScope(scope, event.oldPath);
    if (oldInScope && newInScope) {
        return event;
    }
    if (oldInScope) {
        return FileChangeEvent{FileChangeType::Removed, event.oldPath, {}, event.coversSubtree};
    }
    if (newInScope) {
        return FileChangeEvent{FileChangeType::Added, event.path, {}, event.coversSubtree};
    }
    return std::nullopt;
}

}  // namespace indexed
