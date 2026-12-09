#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace indexed {

enum class FileChangeType { Added, Removed, Renamed, Modified };

struct FileChangeEvent {
    FileChangeType type;
    std::string path;
    std::string oldPath;  // only set for Renamed
    // Set when the event stands for a whole directory tree whose contents
    // the monitor will not report one by one: a directory renamed, moved
    // out of or moved into the watched tree. Indexer then moves, removes or
    // walks the subtree (docs/adr/0015).
    bool coversSubtree = false;
};

using ChangeCallback = std::function<void(const FileChangeEvent&)>;

// How much of its root a monitor is actually watching (docs/adr/0015). A
// whole-filesystem backend (fanotify) is always complete; a per-directory
// backend (inotify) is incomplete once its watch budget or the kernel's
// fs.inotify.max_user_watches refused a directory.
struct MonitorCoverage {
    bool complete = true;
    uint64_t watchedDirectories = 0;
};

using CoverageCallback = std::function<void(const MonitorCoverage&)>;

// One root to monitor. excludedPaths are canonical (CanonicalizeBestEffort),
// exactly as WalkScanner applies them, so a monitor watches no more than the
// scanner indexes.
struct MonitorRequest {
    std::string root;
    std::vector<std::string> excludedPaths;
    ChangeCallback onChange;
    // Optional. Called on the monitoring thread once the initial watch set is
    // in place, and again when it becomes incomplete.
    CoverageCallback onCoverage;
};

// Implemented by FanotifyMonitor (privileged) / InotifyWatcher (unprivileged
// fallback). Indexer depends only on this interface, so it is tested
// against a mock.
class IChangeMonitor {
public:
    virtual ~IChangeMonitor() = default;
    virtual bool IsAvailable(const std::string& root) const = 0;
    // Blocks until stopToken is set; invokes request.onChange for each live
    // change on the calling thread. A monitor may report events outside
    // request's scope (fanotify marks a whole filesystem); Indexer filters
    // them (docs/adr/0015).
    virtual void StartMonitoring(const MonitorRequest& request,
                                 const std::atomic<bool>& stopToken) = 0;
};

}  // namespace indexed
