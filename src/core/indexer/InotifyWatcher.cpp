#include "indexer/InotifyWatcher.h"

#include <poll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform/WalkBoundary.h"
#include "settings/PathUtils.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace indexed {

namespace {

namespace fs = std::filesystem;

constexpr int kPollTimeoutMs = 150;
// IN_CLOSE_WRITE, not IN_MODIFY: one Modified per completed write rather than
// one per write() call (a download or a build would otherwise refresh the
// results hundreds of times a second; docs/adr/0015). IN_ONLYDIR and
// IN_DONT_FOLLOW make the kernel refuse anything that turned into a file or a
// symlink between our lstat and the watch.
constexpr uint32_t kWatchMask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                                IN_CLOSE_WRITE | IN_ONLYDIR | IN_DONT_FOLLOW;
// Matches WalkScanner's getdents buffer sizing convention: a generous fixed
// size rather than trying to size exactly for one event.
constexpr size_t kEventBufferSize = 65536;
// When the kernel's own limit runs out, this share of the budget's watches
// is given back so other programs (the desktop, file managers) can watch
// again (docs/adr/0015).
constexpr size_t kReserveDivisor = 10;
// While coverage is partial, the watched count is reported again at most this
// often when it changes (each report rewrites the helper's status file).
constexpr auto kCountReportInterval = std::chrono::seconds(1);

std::string JoinPath(const std::string& dir, std::string_view name) {
    if (dir.size() == 1 && dir.front() == '/') {
        return "/" + std::string(name);
    }
    return dir + "/" + std::string(name);
}

// Every watch this session holds, by wd. A watch is attached while the
// directory it names is in the tree at a known path: events from it are
// reported, under that path. A watch is detached while its directory is on
// the move (between a MOVED_FROM and its MOVED_TO) or gone (deleted, its
// IN_IGNORED still to come): events from it are dropped, and its path is
// free for a new directory to be watched at.
class WatchTable {
public:
    // Records a new watch at `path`. Returns false when `wd` was already
    // held (inotify_add_watch returns the existing wd for an inode it
    // already watches): it is re-attached at `path` and no new watch exists.
    bool Add(int wd, const std::string& path) {
        const bool isNew = byWd_.count(wd) == 0;
        if (!isNew) {
            Detach(wd);
        }
        Attach(wd, path);
        if (isNew) {
            addOrder_.push_back(wd);
            CompactAddOrder();
        }
        return isNew;
    }

    // Forgets `wd`. True if it was held, so its budget slot is returned
    // exactly once whether we removed it or the kernel did (IN_IGNORED).
    bool Remove(int wd) {
        if (byWd_.count(wd) == 0) {
            return false;
        }
        Detach(wd);
        byWd_.erase(wd);
        return true;
    }

    // The path events from `wd` are reported under, or nullptr if `wd` is
    // detached or unknown.
    const std::string* AttachedPathFor(int wd) const {
        const auto it = byWd_.find(wd);
        return it != byWd_.end() && it->second.attached ? &it->second.path : nullptr;
    }

    bool IsAttached(const std::string& path) const { return attached_.count(path) != 0; }

    // The watch attached at `path`, or -1.
    int AttachedWd(const std::string& path) const {
        const auto it = attached_.find(path);
        return it != attached_.end() ? it->second : -1;
    }

    // Detaches the watches on `dir` and beneath it, returning their wds.
    std::vector<int> DetachUnder(const std::string& dir) {
        std::vector<int> wds = AttachedUnder(dir);
        for (int wd : wds) {
            Detach(wd);
        }
        return wds;
    }

    // Re-attaches watches detached from beneath `from` at the same place
    // beneath `to` (a directory renamed within the tree: its watches follow
    // the inode). Watches since forgotten are skipped.
    void ReattachUnder(const std::vector<int>& wds, const std::string& from,
                       const std::string& to) {
        for (int wd : wds) {
            const auto it = byWd_.find(wd);
            if (it == byWd_.end() || it->second.attached) {
                continue;
            }
            Attach(wd, to + it->second.path.substr(from.size()));
        }
    }

    // Up to `count` of the most recently added watches, newest first, never
    // `keepWd`.
    std::vector<int> NewestExcept(size_t count, int keepWd) const {
        std::vector<int> wds;
        for (auto it = addOrder_.rbegin(); it != addOrder_.rend() && wds.size() < count; ++it) {
            if (*it != keepWd && byWd_.count(*it) != 0) {
                wds.push_back(*it);
            }
        }
        return wds;
    }

    size_t Size() const { return byWd_.size(); }

private:
    struct Watch {
        std::string path;
        bool attached = false;
    };

    void Attach(int wd, const std::string& path) {
        const auto displaced = attached_.find(path);
        if (displaced != attached_.end()) {
            // A directory replaced another at this path (rename over it):
            // the old one's watch is on its way out.
            byWd_[displaced->second].attached = false;
            attached_.erase(displaced);
        }
        Watch& watch = byWd_[wd];
        watch.path = path;
        watch.attached = true;
        attached_[path] = wd;
    }

    void Detach(int wd) {
        Watch& watch = byWd_[wd];
        if (watch.attached) {
            attached_.erase(watch.path);
            watch.attached = false;
        }
    }

    // Ordered map, so a subtree is a contiguous range: `dir` itself, then
    // [dir + "/", dir + "0"), '0' being the byte after '/'.
    std::vector<int> AttachedUnder(const std::string& dir) const {
        std::vector<int> wds;
        const auto self = attached_.find(dir);
        if (self != attached_.end()) {
            wds.push_back(self->second);
        }
        const std::string prefix = dir == "/" ? dir : dir + "/";
        const std::string end = prefix.substr(0, prefix.size() - 1) + "0";
        for (auto it = attached_.lower_bound(prefix); it != attached_.end() && it->first < end;
             ++it) {
            wds.push_back(it->second);
        }
        return wds;
    }

    // addOrder_ keeps forgotten wds until they outnumber the live ones.
    void CompactAddOrder() {
        if (addOrder_.size() <= 2 * byWd_.size() + 64) {
            return;
        }
        std::erase_if(addOrder_, [this](int wd) { return byWd_.count(wd) == 0; });
    }

    std::unordered_map<int, Watch> byWd_;
    std::map<std::string, int> attached_;
    std::vector<int> addOrder_;
};

// A MOVED_FROM awaiting its MOVED_TO. The kernel queues the two back to
// back, so any other event in between means it has none: it moved out.
struct PendingMove {
    uint32_t cookie = 0;
    std::string path;
    bool isDir = false;
    std::vector<int> detachedWds;
};

enum class AddResult { Watched, Refused, Failed };

// The watches of one StartMonitoring call, and the scope rules they follow
// (docs/adr/0015): the root and every directory beneath it on the root's
// filesystem, minus excluded folders and symlinks, each drawn from the shared
// budget.
class WatchSession {
public:
    WatchSession(int fd, const std::vector<std::string>& excludedPaths, InotifyWatchBudget& budget,
                 std::atomic<bool>& limitExceeded, const std::atomic<bool>& stopToken)
        : fd_(fd),
          excludedPaths_(excludedPaths),
          budget_(budget),
          limitExceeded_(limitExceeded),
          stopToken_(stopToken) {}

    WatchSession(const WatchSession&) = delete;
    WatchSession& operator=(const WatchSession&) = delete;

    bool IsExcluded(std::string_view path) const { return IsPathExcluded(path, excludedPaths_); }

    // Watches the root and its tree. False if the root itself could not be
    // watched, so nothing in it is.
    bool WatchRoot(const std::string& root, dev_t rootDev) {
        // IN_MOVE_SELF on the root only: a root renamed away is gone from
        // its path (moved subfolders are reported by their parents).
        if (AddWatch(root, IN_MOVE_SELF) != AddResult::Watched) {
            return false;
        }
        rootWd_ = watches_.AttachedWd(root);
        WatchTree(root, rootDev);
        return true;
    }

    // The device of `path`, an entry at `depth` of a walk, when the walk
    // enters it (docs/adr/0017); nullopt for anything excluded, a mount
    // point, a snapshot, or an entry whose parent the walk never entered.
    std::optional<dev_t> EnteredDevice(const std::string& path, const WalkDeviceStack& devices,
                                       int depth) const {
        const std::optional<dev_t> parentDev = devices.ParentOf(depth);
        if (!parentDev || IsExcluded(path)) {
            return std::nullopt;
        }
        return DeviceIfWalkEnters(path, *parentDev);
    }

    // Watches `dir` and every in-scope directory beneath it. Stops at the
    // first refusal from the budget or the kernel: past that point nothing
    // more can be watched, so walking on would only cost time.
    void WatchTree(const std::string& dir, dev_t dirDev) {
        if (AddWatch(dir) != AddResult::Watched) {
            return;
        }
        WalkDeviceStack devices(dirDev);
        std::error_code walkEc;
        fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied,
                                            walkEc);
        for (; !walkEc && it != fs::recursive_directory_iterator(); it.increment(walkEc)) {
            if (stopToken_.load(std::memory_order_relaxed)) {
                return;  // monitoring is being stopped; don't finish a whole-tree walk
            }
            std::error_code ec;
            // Only a directory Entered below is gone into: `devices` has no
            // parent for anything else.
            if (it->is_symlink(ec) || ec || !it->is_directory(ec) || ec) {
                it.disable_recursion_pending();
                continue;  // symlinks are never followed, never watched
            }
            const std::string path = it->path().string();
            // A mount point or a snapshot is not entered (docs/adr/0017).
            const std::optional<dev_t> dev = EnteredDevice(path, devices, it.depth());
            if (!dev) {
                it.disable_recursion_pending();
                continue;
            }
            devices.Entered(it.depth(), *dev);
            if (AddWatch(path) == AddResult::Refused) {
                return;
            }
        }
    }

    // A directory moved into the tree: watched under the usual rules. Its
    // contents are not reported; the event covers its subtree and Indexer
    // walks it.
    void WatchMovedInTree(const std::string& dir) {
        if (const std::optional<dev_t> dirDev = DeviceIfWalkEntersPath(dir)) {
            WatchTree(dir, *dirDev);
        }
    }

    // Handles a directory created inside the watched tree live (IN_CREATE
    // with IN_ISDIR), already reported by the caller: in one walk, watch its
    // subtree and emit an Added for everything already inside it.
    //
    // The emit is not redundant with the IN_CREATE that triggered this.
    // Between the directory being created and inotify_add_watch registering
    // a watch on it, the kernel generates no events for anything happening
    // inside it -- so a `mkdir d && touch d/f` pair would otherwise lose `f`
    // entirely. Each directory is watched before it is listed, so anything
    // made in it after the listing is reported by the watch. Re-emitting an
    // entry that a later event also reports is harmless: the consumer
    // (Indexer::ApplyChangeEvent) re-stats and ApplyAdds, which replaces the
    // entry. Entries are emitted even once the budget is spent: the index
    // stays right, only later changes inside unwatched folders are missed.
    void WatchAndEmitNewSubtree(const std::string& dir, const ChangeCallback& onChange) {
        const std::optional<dev_t> dirDev = DeviceIfWalkEntersPath(dir);
        if (!dirDev) {
            return;  // a mount point or a snapshot: listed (by the caller), never entered
        }
        bool watching = AddWatch(dir) != AddResult::Refused;
        WalkDeviceStack devices(*dirDev);

        std::error_code walkEc;
        fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied,
                                            walkEc);
        for (; !walkEc && it != fs::recursive_directory_iterator(); it.increment(walkEc)) {
            if (stopToken_.load(std::memory_order_relaxed)) {
                return;  // monitoring is being stopped
            }
            std::error_code ec;
            if (it->is_symlink(ec) || ec) {
                it.disable_recursion_pending();
                continue;  // never followed (mirrors WalkScanner / WatchTree)
            }
            const std::string path = it->path().string();
            if (IsExcluded(path)) {
                it.disable_recursion_pending();
                continue;
            }
            onChange(FileChangeEvent{FileChangeType::Added, path, std::string()});
            if (!it->is_directory(ec) || ec) {
                it.disable_recursion_pending();
                continue;
            }
            const std::optional<dev_t> dev = EnteredDevice(path, devices, it.depth());
            if (!dev) {
                it.disable_recursion_pending();
                continue;
            }
            devices.Entered(it.depth(), *dev);
            if (watching && AddWatch(path) == AddResult::Refused) {
                watching = false;  // past the first refusal nothing more can be watched
            }
        }
    }

    // Detaches the watches on `dir` and beneath it (see WatchTable).
    std::vector<int> DetachTree(const std::string& dir) { return watches_.DetachUnder(dir); }

    void ReattachTree(const std::vector<int>& wds, const std::string& from, const std::string& to) {
        watches_.ReattachUnder(wds, from, to);
    }

    // Removes watches that left the tree, returning their slots now rather
    // than when their IN_IGNORED arrives.
    void RemoveWatches(const std::vector<int>& wds) {
        for (int wd : wds) {
            inotify_rm_watch(fd_, wd);
            OnWatchGone(wd);
        }
    }

    // The kernel dropped `wd` (IN_IGNORED), or we removed it.
    void OnWatchGone(int wd) {
        if (watches_.Remove(wd)) {
            budget_.Release();
        }
    }

    const std::string* AttachedPathFor(int wd) const { return watches_.AttachedPathFor(wd); }

    int RootWd() const { return rootWd_; }

    size_t WatchCount() const { return watches_.Size(); }

    // Gives back watches another watcher asked for when the kernel's limit
    // ran out (OnKernelLimitReached), newest first and never the root.
    // Coverage is then partial.
    void PayGiveBack() {
        const size_t taken = budget_.TakeGiveBack(watches_.Size() > 0 ? watches_.Size() - 1 : 0);
        if (taken > 0) {
            limitExceeded_.store(true, std::memory_order_relaxed);
            RemoveWatches(watches_.NewestExcept(taken, rootWd_));
            budget_.CapAt(budget_.InUse());
        }
    }

    // Returns every slot still held. Call once, before closing the fd.
    void ReleaseAll() { budget_.Release(watches_.Size()); }

private:
    AddResult AddWatch(const std::string& dir, uint32_t extraMask = 0) {
        if (watches_.IsAttached(dir)) {
            return AddResult::Watched;
        }
        if (!budget_.TryAcquire()) {
            limitExceeded_.store(true, std::memory_order_relaxed);
            return AddResult::Refused;
        }
        const int wd = inotify_add_watch(fd_, dir.c_str(), kWatchMask | extraMask);
        if (wd < 0) {
            const int error = errno;
            budget_.Release();
            if (error == ENOSPC) {
                OnKernelLimitReached();
                return AddResult::Refused;
            }
            return AddResult::Failed;  // e.g. vanished or unreadable: skip just this one
        }
        if (!watches_.Add(wd, dir)) {
            budget_.Release();  // an inode we already watch: no new watch exists
        }
        return AddResult::Watched;
    }

    // fs.inotify.max_user_watches ran out before the budget did: other
    // programs hold the rest. Keeping everything would leave them none
    // (desktops then ask the user to raise the limit), so give back a tenth
    // of the budget, newest watches first and never the root, and cap the
    // budget where it now stands so it doesn't take them again.
    // What this watcher can't give back, the others give back for it
    // (PayGiveBack): the reserve is the process's, not one root's.
    void OnKernelLimitReached() {
        limitExceeded_.store(true, std::memory_order_relaxed);
        const size_t reserve = budget_.Limit() / kReserveDivisor;
        const std::vector<int> wds = watches_.NewestExcept(reserve, rootWd_);
        RemoveWatches(wds);
        budget_.RequestGiveBack(reserve - std::min(reserve, wds.size()), watches_.Size());
        // Lowered as watches are actually given back (here and in
        // PayGiveBack), so it never drops below what is held.
        budget_.CapAt(budget_.InUse());
    }

    const int fd_;
    const std::vector<std::string>& excludedPaths_;
    InotifyWatchBudget& budget_;
    std::atomic<bool>& limitExceeded_;
    const std::atomic<bool>& stopToken_;
    WatchTable watches_;
    int rootWd_ = -1;
};

}  // namespace

InotifyWatcher::InotifyWatcher(std::shared_ptr<InotifyWatchBudget> budget)
    : budget_(std::move(budget)) {}

InotifyWatcher::InotifyWatcher()
    : InotifyWatcher(std::make_shared<InotifyWatchBudget>(InotifyWatchBudget::FromSystemLimit())) {}

bool InotifyWatcher::IsAvailable(const std::string& root) const {
    std::error_code ec;
    if (!fs::is_directory(root, ec) || ec) {
        return false;
    }
    int fd = inotify_init1(IN_NONBLOCK);
    if (fd < 0) {
        return false;
    }
    close(fd);
    return true;
}

void InotifyWatcher::StartMonitoring(const MonitorRequest& request,
                                     const std::atomic<bool>& stopToken) {
    const std::string& root = request.root;
    const ChangeCallback& onChange = request.onChange;
    const auto reportCoverage = [&](const MonitorCoverage& coverage) {
        if (request.onCoverage) {
            request.onCoverage(coverage);
        }
    };

    struct stat rootStat{};
    if (lstat(root.c_str(), &rootStat) != 0 || !S_ISDIR(rootStat.st_mode)) {
        return;
    }

    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) {
        return;
    }

    WatchSession session(fd, request.excludedPaths, *budget_, watchLimitExceeded_, stopToken);
    budget_->JoinSession();
    // An excluded root has nothing in scope to watch, which is complete.
    const bool rootWatched = session.IsExcluded(root) || session.WatchRoot(root, rootStat.st_dev);
    initialWatchCount_.store(session.WatchCount());
    bool eventsLost = false;
    const auto isComplete = [&] {
        return rootWatched && !eventsLost && !watchLimitExceeded_.load(std::memory_order_relaxed);
    };
    bool reportedComplete = isComplete();
    size_t reportedCount = session.WatchCount();
    reportCoverage(MonitorCoverage{reportedComplete, reportedCount});
    auto reportedAt = std::chrono::steady_clock::now();

    std::vector<char> buffer(kEventBufferSize);
    std::optional<PendingMove> pendingMove;
    // An unpaired MOVED_FROM left the tree (§7.2): report it removed, with
    // its whole subtree if it was a directory, and drop its watches.
    const auto flushPendingMove = [&] {
        if (!pendingMove.has_value()) {
            return;
        }
        FileChangeEvent removed{FileChangeType::Removed, pendingMove->path, std::string()};
        removed.coversSubtree = pendingMove->isDir;
        onChange(removed);
        session.RemoveWatches(pendingMove->detachedWds);
        pendingMove.reset();
    };

    // Paths whose watch the kernel dropped in this batch: a folder deleted
    // with its contents (rm -rf) loses its watch before its parent reports
    // the deletion, and its contents were reported through that watch.
    std::unordered_set<std::string> droppedWatchPaths;
    bool rootLost = false;

    while (!rootLost && !stopToken.load(std::memory_order_relaxed)) {
        struct pollfd pfd{fd, POLLIN, 0};
        int pollRc = poll(&pfd, 1, kPollTimeoutMs);
        // On a timeout (or EINTR) there is nothing to read, but watches
        // asked back are still paid and coverage reported below.
        ssize_t nread = pollRc > 0 ? read(fd, buffer.data(), buffer.size()) : 0;
        while (nread > 0 && !rootLost) {
            ssize_t offset = 0;
            while (offset < nread && !rootLost) {
                auto* event = reinterpret_cast<struct inotify_event*>(buffer.data() + offset);
                offset += static_cast<ssize_t>(sizeof(struct inotify_event) + event->len);

                const bool isMovedTo = (event->mask & IN_MOVED_TO) != 0;
                if (pendingMove.has_value() &&
                    !(isMovedTo && event->cookie == pendingMove->cookie)) {
                    flushPendingMove();
                }
                if ((event->mask & IN_Q_OVERFLOW) != 0) {
                    eventsLost = true;  // the kernel dropped events: some changes are missed
                    continue;
                }
                if (event->wd == session.RootWd() &&
                    (event->mask & (IN_IGNORED | IN_MOVE_SELF | IN_UNMOUNT)) != 0) {
                    // The root was deleted, renamed away or unmounted: nothing
                    // at its path is watched any more. End, reported
                    // incomplete; a later restart watches whatever is there.
                    rootLost = true;
                    continue;
                }
                if ((event->mask & IN_IGNORED) != 0) {
                    if (const std::string* gone = session.AttachedPathFor(event->wd)) {
                        droppedWatchPaths.insert(*gone);
                    }
                    session.OnWatchGone(event->wd);
                    continue;
                }

                const std::string* parentPath = session.AttachedPathFor(event->wd);
                if (parentPath == nullptr) {
                    continue;  // a watch that left the tree or is on the move
                }
                const std::string path =
                    event->len > 0 ? JoinPath(*parentPath, event->name) : *parentPath;
                const bool isDir = (event->mask & IN_ISDIR) != 0;

                // An excluded folder's parent is watched, so the folder's
                // own creation, deletion or renaming still arrives here. It
                // is out of scope: never reported, never watched. A rename
                // onto an excluded path leaves its MOVED_FROM unpaired, so it
                // is reported as moved out of the tree.
                if (session.IsExcluded(path)) {
                    continue;
                }

                if ((event->mask & IN_CREATE) != 0) {
                    onChange(FileChangeEvent{FileChangeType::Added, path, std::string()});
                    if (isDir) {
                        session.WatchAndEmitNewSubtree(path, onChange);
                    }
                } else if ((event->mask & IN_DELETE) != 0) {
                    FileChangeEvent removed{FileChangeType::Removed, path, std::string()};
                    if (isDir) {
                        // Its watch goes now, so a directory made at the same
                        // path before the IN_IGNORED arrives is watched
                        // afresh. A folder that was watched had its contents'
                        // deletions reported; one that wasn't covers its
                        // subtree.
                        const std::vector<int> wds = session.DetachTree(path);
                        const bool wasWatched = !wds.empty() || droppedWatchPaths.erase(path) != 0;
                        removed.coversSubtree = !wasWatched;
                        session.RemoveWatches(wds);
                    }
                    onChange(removed);
                } else if ((event->mask & IN_MOVED_FROM) != 0) {
                    pendingMove =
                        PendingMove{event->cookie, path, isDir,
                                    isDir ? session.DetachTree(path) : std::vector<int>{}};
                } else if (isMovedTo) {
                    if (pendingMove.has_value()) {
                        // Renamed within the tree: its watches follow it.
                        session.ReattachTree(pendingMove->detachedWds, pendingMove->path, path);
                        FileChangeEvent renamed{FileChangeType::Renamed, path, pendingMove->path};
                        renamed.coversSubtree = isDir;
                        pendingMove.reset();
                        onChange(renamed);
                    } else {
                        // Moved in from outside the watched tree (§7.2).
                        if (isDir) {
                            session.WatchMovedInTree(path);
                        }
                        FileChangeEvent added{FileChangeType::Added, path, std::string()};
                        added.coversSubtree = isDir;
                        onChange(added);
                    }
                } else if ((event->mask & IN_CLOSE_WRITE) != 0) {
                    onChange(FileChangeEvent{FileChangeType::Modified, path, std::string()});
                }
            }
            if (stopToken.load(std::memory_order_relaxed)) {
                break;  // a steady stream of events must not hold up a stop
            }
            nread = read(fd, buffer.data(), buffer.size());
        }
        flushPendingMove();
        droppedWatchPaths.clear();
        session.PayGiveBack();

        // Completeness only ever drops. While partial, the count shown in
        // the status bar follows the tree, at most once a second.
        const auto now = std::chrono::steady_clock::now();
        const bool dropped = reportedComplete && (rootLost || !isComplete());
        const bool countMoved = !reportedComplete && session.WatchCount() != reportedCount &&
                                now - reportedAt >= kCountReportInterval;
        if (dropped || countMoved) {
            reportedComplete = false;
            reportedCount = session.WatchCount();
            reportedAt = now;
            reportCoverage(MonitorCoverage{false, reportedCount});
        }
    }

    session.ReleaseAll();
    budget_->LeaveSession();
    close(fd);
}

bool InotifyWatcher::WatchLimitExceeded() const {
    return watchLimitExceeded_.load(std::memory_order_relaxed);
}

size_t InotifyWatcher::InitialWatchCount() const {
    return initialWatchCount_.load();
}

}  // namespace indexed
