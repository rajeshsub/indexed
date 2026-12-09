#pragma once

#include <atomic>
#include <cstddef>
#include <string_view>

namespace indexed {

// Process-wide cap on inotify watches (docs/adr/0015).
// fs.inotify.max_user_watches is shared by every process the user runs (the
// desktop, file managers, editors, sync clients), so indexed takes at most
// half of it and leaves the rest free; directories past the cap go
// unwatched and the GUI says live updates are partial. One instance is
// shared by every InotifyWatcher in the process. Thread-safe.
class InotifyWatchBudget {
public:
    explicit InotifyWatchBudget(size_t limit);

    // Half of the value in /proc/sys/fs/inotify/max_user_watches.
    static size_t FromSystemLimit();
    // Half of `sysctlContents` parsed as a positive integer; half of the
    // kernel's minimum (8192) when it is empty, malformed or zero.
    static size_t LimitFromSysctl(std::string_view sysctlContents);

    // Takes one watch slot; false once the limit is reached.
    bool TryAcquire();
    void Release(size_t count = 1);
    // Lowers the limit to `limit` (never raises it). Used when the kernel's
    // own limit ran out first: the budget then stops short of where the
    // kernel refused, so watches given back stay free for other programs.
    void CapAt(size_t limit);

    size_t Limit() const;
    size_t InUse() const;

private:
    std::atomic<size_t> limit_;
    std::atomic<size_t> inUse_{0};
};

}  // namespace indexed
