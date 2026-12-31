#include "indexer/WalkScanner.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "platform/SafePath.h"
#include "platform/WalkBoundary.h"
#include "settings/PathUtils.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace indexed {

namespace {

constexpr size_t kGetdentsBufferSize = 65536;
constexpr auto kQueuePollInterval = std::chrono::milliseconds(5);

std::string JoinPath(const std::string& dir, std::string_view name) {
    if (dir.size() == 1 && dir.front() == '/') {
        return "/" + std::string(name);
    }
    return dir + "/" + std::string(name);
}

// One pending directory to walk, with its own device: a child directory on
// another device is a btrfs subvolume or a mount point, which the walk
// boundary tells apart (docs/adr/0017). A child the walk does not enter is
// still emitted.
struct DirJob {
    std::string path;
    dev_t dev;
};

// Shared work queue draining directory jobs across worker threads. This is a
// single shared queue rather than per-thread deques with explicit stealing:
// at directory-job granularity a shared queue already load-balances well
// without the added complexity, while still satisfying "work-stealing pool"
// in spirit (any idle worker can immediately pick up any pending job).
class DirectoryQueue {
public:
    void Push(DirJob job) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            jobs_.push_back(std::move(job));
        }
        cv_.notify_one();
    }

    // Returns nullopt once there is no more work anywhere (queue empty and
    // no job currently being processed by any worker) or cancellation has
    // been requested. Polls cancelToken on a short interval so external
    // cancellation is noticed promptly even without a matching Push/Done.
    std::optional<DirJob> Pop(const std::atomic<bool>& cancelToken) {
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            if (cancelToken.load(std::memory_order_relaxed)) {
                return std::nullopt;
            }
            if (!jobs_.empty()) {
                DirJob job = std::move(jobs_.front());
                jobs_.pop_front();
                ++inFlight_;
                return job;
            }
            if (inFlight_ == 0) {
                return std::nullopt;
            }
            cv_.wait_for(lock, kQueuePollInterval);
        }
    }

    size_t Pending() {
        std::lock_guard<std::mutex> lock(mutex_);
        return jobs_.size();
    }

    void Done() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            --inFlight_;
        }
        cv_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<DirJob> jobs_;
    int inFlight_ = 0;
};

// Builds a FileEntry from a completed statx. `fullPath` is the full path; its
// final component becomes the name. Shared by the directory walk, the
// single-file-root path and StatPath so the three never drift on size/mtime
// units or the hidden/directory attribute rules.
FileEntry MakeFileEntry(const std::string& fullPath, const struct statx& stx) {
    const size_t slash = fullPath.find_last_of('/');
    std::string name = slash == std::string::npos ? fullPath : fullPath.substr(slash + 1);

    uint32_t attributes = 0;
    if (S_ISDIR(stx.stx_mode)) {
        attributes |= kAttrDirectory;
    }
    if (!name.empty() && name.front() == '.') {
        attributes |= kAttrHidden;
    }

    FileEntry fileEntry;
    fileEntry.name = std::move(name);
    fileEntry.path = fullPath;
    fileEntry.size = stx.stx_size;
    fileEntry.lastModified = static_cast<uint64_t>(stx.stx_mtime.tv_sec) * 1'000'000'000ULL +
                             static_cast<uint64_t>(stx.stx_mtime.tv_nsec);
    fileEntry.attributes = attributes;
    return fileEntry;
}

void EmitFileEntry(const std::string& fullPath, const struct statx& stx,
                   const ScanCallback& onEntry) {
    onEntry(MakeFileEntry(fullPath, stx));
}

// `onQueued` (may be empty) runs after each subdirectory is queued.
void ProcessDirectory(const DirJob& job, const std::vector<std::string>& excludedNormalized,
                      DirectoryQueue& queue, const ScanCallback& onEntry,
                      const ProgressCallback& onProgress, std::atomic<uint64_t>& filesFound,
                      const std::atomic<bool>& cancelToken, const std::function<void()>& onQueued) {
    // Queued by path a while ago: if a folder on the way has been replaced by
    // a link since, following it would list a place the user never chose, or
    // excluded.
    int fd = OpenDirectoryNoSymlinks(job.path);
    if (fd < 0) {
        return;
    }

    std::vector<char> buffer(kGetdentsBufferSize);
    while (!cancelToken.load(std::memory_order_relaxed)) {
        long nread = syscall(SYS_getdents64, fd, buffer.data(), buffer.size());
        if (nread <= 0) {
            break;
        }

        long offset = 0;
        while (offset < nread) {
            auto* entry = reinterpret_cast<struct dirent64*>(buffer.data() + offset);
            if (entry->d_reclen == 0) {
                break;  // defensive: malformed record, avoid an infinite loop
            }
            offset += entry->d_reclen;

            std::string_view name(entry->d_name);
            if (name == "." || name == "..") {
                continue;
            }
            if (entry->d_type == DT_LNK) {
                continue;  // fast path: known symlink, never followed/emitted
            }

            struct statx stx{};
            int statxRc = statx(fd, entry->d_name, AT_STATX_DONT_SYNC | AT_SYMLINK_NOFOLLOW,
                                STATX_SIZE | STATX_MTIME | STATX_TYPE | STATX_MODE, &stx);
            if (statxRc != 0) {
                continue;  // vanished/inaccessible between listing and stat; skip
            }
            if (S_ISLNK(stx.stx_mode)) {
                continue;  // d_type was DT_UNKNOWN; statx is the authority
            }

            std::string childPath = JoinPath(job.path, name);
            if (IsPathExcluded(childPath, excludedNormalized)) {
                continue;
            }

            const bool isDir = S_ISDIR(stx.stx_mode);

            EmitFileEntry(childPath, stx, onEntry);
            filesFound.fetch_add(1, std::memory_order_relaxed);

            // A mount point, even one the user selected, is never entered
            // here: a selected one is walked as a root of its own.
            if (isDir && WalkEntersChild(fd, entry->d_name, stx, job.dev)) {
                queue.Push(DirJob{childPath, StatxDevice(stx)});
                if (onQueued) {
                    onQueued();
                }
            }
        }
    }

    close(fd);
    onProgress(filesFound.load(std::memory_order_relaxed), job.path);
}

}  // namespace

bool WalkScanner::FastScanAvailable(const std::string& /*root*/) const {
    return false;
}

void WalkScanner::Scan(const ScanOptions& options, ScanCallback onEntry,
                       ProgressCallback onProgress, const std::atomic<bool>& cancelToken) {
    // Defensive: callers should already pass a collapsed list (Settings
    // enforces it), but WalkScanner is a public API -- drop nested roots a
    // walk of another root reaches, so nothing is emitted twice
    // (indexed-plan.md §7.1, §18). One on another mount (/home inside /) is
    // kept and walked on its own. CollapseRedundantRoots already
    // canonicalizes each survivor.
    // A folder reported by live monitoring is canonical already, and resolving
    // it again could follow a link put there since.
    const std::vector<std::string> canonicalRoots =
        options.rootsAreSelected ? CollapseRedundantRoots(options.rootPaths) : options.rootPaths;

    std::vector<std::string> excludedNormalized(options.excludedPaths.size());
    std::transform(options.excludedPaths.begin(), options.excludedPaths.end(),
                   excludedNormalized.begin(), CanonicalizeBestEffort);

    std::atomic<uint64_t> filesFound{0};

    DirectoryQueue queue;
    for (const auto& root : canonicalRoots) {
        if (IsPathExcluded(root, excludedNormalized)) {
            continue;
        }
        struct statx stx{};
        if (statx(AT_FDCWD, root.c_str(), AT_STATX_DONT_SYNC | AT_SYMLINK_NOFOLLOW,
                  STATX_SIZE | STATX_MTIME | STATX_TYPE | STATX_MODE, &stx) != 0) {
            continue;  // root does not exist / not accessible; skip it
        }
        if (S_ISLNK(stx.stx_mode)) {
            continue;  // no-follow-symlinks policy applies to roots too
        }
        if (!S_ISDIR(stx.stx_mode)) {
            // A regular-file root: emit it directly rather than trying to
            // openat() it O_DIRECTORY.
            EmitFileEntry(root, stx, onEntry);
            filesFound.fetch_add(1, std::memory_order_relaxed);
            onProgress(filesFound.load(std::memory_order_relaxed), root);
            continue;
        }
        if (!options.rootsAreSelected && !WalkEntersPath(root)) {
            continue;  // e.g. a snapshot moved in: listed by the caller, never entered
        }
        queue.Push(DirJob{root, StatxDevice(stx)});
    }

    // The calling thread walks; helpers join as soon as directories queue up
    // (even while it is still listing a large one), so a small walk (a folder
    // moved in while monitoring) starts no thread. Only the calling thread
    // starts helpers.
    const size_t maxHelpers = std::max(1U, std::thread::hardware_concurrency()) - 1;
    const std::function<void()> noHelpers;
    const auto helperLoop = [&] {
        while (std::optional<DirJob> job = queue.Pop(cancelToken)) {
            ProcessDirectory(*job, excludedNormalized, queue, onEntry, onProgress, filesFound,
                             cancelToken, noHelpers);
            queue.Done();
        }
    };
    std::vector<std::thread> helpers;
    const std::function<void()> startHelpers = [&] {
        if (helpers.size() < maxHelpers && queue.Pending() > helpers.size()) {
            helpers.emplace_back(helperLoop);
        }
    };
    while (std::optional<DirJob> job = queue.Pop(cancelToken)) {
        ProcessDirectory(*job, excludedNormalized, queue, onEntry, onProgress, filesFound,
                         cancelToken, startHelpers);
        queue.Done();
    }
    for (auto& helper : helpers) {
        helper.join();
    }
}

std::optional<FileEntry> WalkScanner::StatPath(const std::string& path) const {
    // Through the parent, so a parent folder replaced by a link is refused.
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return std::nullopt;
    }
    const std::string name = path.substr(slash + 1);
    const int parentFd = OpenDirectoryNoSymlinks(slash == 0 ? "/" : path.substr(0, slash), O_PATH);
    if (parentFd < 0) {
        return std::nullopt;
    }
    struct statx stx{};
    // An empty name is "/" itself (its parent is "/").
    const int statxRc =
        statx(parentFd, name.empty() ? "." : name.c_str(), AT_STATX_DONT_SYNC | AT_SYMLINK_NOFOLLOW,
              STATX_SIZE | STATX_MTIME | STATX_TYPE | STATX_MODE, &stx);
    close(parentFd);
    if (statxRc != 0) {
        return std::nullopt;
    }
    if (S_ISLNK(stx.stx_mode)) {
        return std::nullopt;
    }
    return MakeFileEntry(path, stx);
}

}  // namespace indexed
