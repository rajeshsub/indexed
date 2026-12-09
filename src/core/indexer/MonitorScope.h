#pragma once

#include "indexer/IChangeMonitor.h"
#include "indexer/IFileSystemScanner.h"
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace indexed {

// What live monitoring may change in the index: the selected roots minus the
// excluded folders, both canonical, exactly as WalkScanner scans them
// (docs/adr/0015). Without this filter a whole-filesystem fanotify mark, or a
// watcher that saw an excluded folder, would add files the scanner never
// indexes and refresh the results for changes nobody can see.
struct MonitorScope {
    std::vector<std::string> roots;          // CollapseRedundantRoots output
    std::vector<std::string> excludedPaths;  // CanonicalizeBestEffort, each
};

MonitorScope MakeMonitorScope(const ScanOptions& options);

// True if `path` lies under (or is) one of scope.roots and under none of
// scope.excludedPaths.
bool IsInScope(const MonitorScope& scope, std::string_view path);

// Returns the event as it applies to `scope`: unchanged when it is wholly
// inside, nullopt when wholly outside. A rename crossing the boundary becomes
// Removed(oldPath) when it leaves the scope and Added(path) when it enters.
std::optional<FileChangeEvent> ScopeEvent(const FileChangeEvent& event, const MonitorScope& scope);

}  // namespace indexed
