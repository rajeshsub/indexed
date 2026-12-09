#pragma once

#include "indexer/IChangeMonitor.h"
#include "indexer/InotifyWatchBudget.h"
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>

namespace indexed {

// Unprivileged live-monitoring backend (indexed-plan.md §7.2), built on
// inotify(7). The fallback IChangeMonitor when FanotifyMonitor's
// CAP_SYS_ADMIN requirement isn't available: inotify needs no privilege, but
// it has no filesystem-wide mark, so it needs one watch per directory, and
// fs.inotify.max_user_watches caps those per user, across every process.
//
// Watches exactly the directories WalkScanner indexes (docs/adr/0015): the
// root and its subdirectories, except excluded folders, symlinks (never
// followed) and directories on another filesystem than the root. New
// subdirectories created or moved in live are watched as they appear, under
// the same rules.
//
// Every watch is drawn from an InotifyWatchBudget shared by the whole
// process. Once the budget, or the kernel limit, refuses a directory, the
// remaining directories stay unwatched, WatchLimitExceeded() turns true and
// coverage is reported incomplete.
//
// Only completed writes are reported (IN_CLOSE_WRITE, not IN_MODIFY): one
// Modified per write-and-close, never one per write() call.
class InotifyWatcher : public IChangeMonitor {
public:
    // Draws watches from `budget`, shared with every other InotifyWatcher in
    // the process.
    explicit InotifyWatcher(std::shared_ptr<InotifyWatchBudget> budget);
    // A private budget sized from the system limit. For a single watcher
    // (tests); the GUI and helper share one budget across roots.
    InotifyWatcher();

    // True for any real, existing directory (inotify needs no special
    // privilege to watch it). False if `root` doesn't exist, or in the rare
    // case inotify_init1() itself fails (e.g. fd exhaustion).
    bool IsAvailable(const std::string& root) const override;

    // Blocks (polling the inotify fd) until stopToken is set. Not
    // reentrant: one InotifyWatcher instance monitors one root at a time.
    // Every watch taken is returned to the budget before this returns.
    void StartMonitoring(const MonitorRequest& request,
                         const std::atomic<bool>& stopToken) override;

    // True once any directory could not be watched because the budget or
    // fs.inotify.max_user_watches (ENOSPC) refused it. Never resets to false
    // for the lifetime of this instance.
    bool WatchLimitExceeded() const;

    // How many directories the initial walk in the last StartMonitoring
    // call put watches on. The walk stops early once stopToken is set, so a
    // caller stopping monitoring never waits for a whole-tree walk.
    size_t InitialWatchCount() const;

private:
    std::shared_ptr<InotifyWatchBudget> budget_;
    std::atomic<bool> watchLimitExceeded_{false};
    std::atomic<size_t> initialWatchCount_{0};
};

}  // namespace indexed
