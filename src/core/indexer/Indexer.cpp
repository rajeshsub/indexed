#include "indexer/Indexer.h"

#include "indexer/MonitorScope.h"
#include "settings/PathUtils.h"
#include "storage/IndexSerializer.h"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <thread>
#include <utility>

namespace indexed {

Indexer::Indexer(IFileSystemScanner& scanner, IIndexStore& store,
                 ChangeMonitorFactory monitorFactory, StatusCallback statusCallback,
                 MutationCallback mutationCallback, IndexFileIo indexFileIo)
    : scanner_(scanner),
      store_(store),
      monitorFactory_(std::move(monitorFactory)),
      statusCallback_(std::move(statusCallback)),
      mutationCallback_(std::move(mutationCallback)),
      indexFileIo_(std::move(indexFileIo)) {}

void Indexer::ReportStatus(IndexerState state, std::string message, uint64_t filesIndexed,
                           std::vector<std::string> locations, uint64_t indexAgeSeconds) {
    if (!statusCallback_) {
        return;
    }
    IndexerStatus status;
    status.state = state;
    status.message = std::move(message);
    status.filesIndexed = filesIndexed;
    status.locations = std::move(locations);
    status.indexAgeSeconds = indexAgeSeconds;
    statusCallback_(status);
}

bool Indexer::StartIndexing(bool force, const ScanOptions& options, const std::string& idxFilePath,
                            uint64_t nowNs, uint64_t staleThresholdSeconds,
                            const std::atomic<bool>* cancelToken) {
    if (!force) {
        IndexSerializer::LoadResult result =
            indexFileIo_.load ? indexFileIo_.load(idxFilePath) : IndexSerializer::Load(idxFilePath);
        if (result.success) {
            const uint64_t ageSeconds = nowNs > result.buildTimestampNs
                                            ? (nowNs - result.buildTimestampNs) / 1'000'000'000ULL
                                            : 0;
            if (ageSeconds <= staleThresholdSeconds) {
                ReportStatus(IndexerState::LoadingIndex, "Loading index from disk", 0,
                             options.rootPaths, ageSeconds);
                LeaveOutExcluded(result.pool, options.excludedPaths);
                const uint64_t leftOut = result.pool.DeletedCount();
                const uint64_t entryCount = result.pool.Count() - leftOut;
                store_.LoadPool(std::move(result.pool), result.buildTimestampNs,
                                result.lastMonitorStopNs);
                if (leftOut > 0) {
                    SaveIndex(idxFilePath, result.buildTimestampNs);
                }
                ReportStatus(IndexerState::Idle, "Index loaded", entryCount, options.rootPaths,
                             ageSeconds);
                return true;
            }
        }
    }

    ReportStatus(IndexerState::Scanning, "Scanning...", 0, options.rootPaths, 0);
    store_.BeginWrite();
    uint64_t filesFound = 0;
    const std::atomic<bool> neverCancelled{false};
    const std::atomic<bool>& cancel = cancelToken != nullptr ? *cancelToken : neverCancelled;
    scanner_.Scan(
        options,
        [this, &filesFound](const FileEntry& entry) {
            store_.AddEntry(entry);
            ++filesFound;
        },
        [this, &options](uint64_t found, const std::string& currentDir) {
            ReportStatus(IndexerState::Scanning, currentDir, found, options.rootPaths, 0);
        },
        cancel);
    if (cancel.load()) {
        // The staged pool is partial: never swap it in or save it.
        store_.AbortWrite();
        return false;
    }
    store_.EndWrite();
    store_.SetBuildTimestamp(nowNs);
    SaveIndex(idxFilePath, nowNs);
    ReportStatus(IndexerState::Idle, "Indexing complete", filesFound, options.rootPaths, 0);
    return true;
}

bool Indexer::IndexPaths(const std::vector<std::string>& paths,
                         const std::vector<std::string>& excludedPaths,
                         const std::atomic<bool>* cancelToken) {
    ScanOptions options;
    options.rootPaths = paths;
    options.excludedPaths = excludedPaths;
    const std::atomic<bool> neverCancelled{false};
    const std::atomic<bool>& cancel = cancelToken != nullptr ? *cancelToken : neverCancelled;
    scanner_.Scan(
        options, [this](const FileEntry& entry) { store_.ApplyAdd(entry); },
        [this, &paths](uint64_t found, const std::string& currentDir) {
            ReportStatus(IndexerState::Scanning, currentDir, found, paths, 0);
        },
        cancel);
    return !cancel.load();
}

void Indexer::RemovePaths(const std::vector<std::string>& paths) {
    for (const std::string& path : paths) {
        store_.RemoveEntriesUnderPath(path);
    }
}

bool Indexer::HideFolders(const std::vector<std::string>& folders, const std::string& idxFilePath) {
    if (folders.empty() || store_.GetBuildTimestamp() == 0) {
        return false;
    }
    RemovePaths(folders);
    PersistLiveChanges(idxFilePath);
    return true;
}

void Indexer::LeaveOutExcluded(IndexPool& pool, const std::vector<std::string>& excludedPaths) {
    std::vector<std::string> canonical(excludedPaths.size());
    std::transform(excludedPaths.begin(), excludedPaths.end(), canonical.begin(),
                   CanonicalizeBestEffort);
    pool.MarkDeletedUnder(canonical);
}

void Indexer::PersistIndex(const std::string& idxFilePath, uint64_t nowNs) {
    store_.SetBuildTimestamp(nowNs);
    SaveIndex(idxFilePath, nowNs);
}

bool Indexer::PersistLiveChanges(const std::string& idxFilePath) {
    return SaveIndex(idxFilePath, std::nullopt);
}

bool Indexer::SaveIndex(const std::string& idxFilePath, std::optional<uint64_t> buildTimestampNs) {
    // GetPool() returns a reference into the live store with no locking of
    // its own (see IIndexStore::GetPool), and a concurrent live-monitoring
    // mutation on another thread can reallocate its backing vectors
    // mid-serialize, so serializing holds the shared lock. Writing (and
    // fsyncing) the result happens after it is released, so those mutations
    // aren't stalled on disk I/O.
    std::vector<char> bytes;
    {
        std::shared_lock lock(store_.GetSearchMutex());
        bytes = IndexSerializer::Serialize(store_.GetPool(),
                                           buildTimestampNs.value_or(store_.GetBuildTimestamp()),
                                           store_.GetLastMonitorStop());
    }
    if (indexFileIo_.save) {
        return indexFileIo_.save(idxFilePath, bytes);
    }
    return IndexSerializer::WriteFileAtomically(idxFilePath, bytes);
}

void Indexer::StartLiveMonitoring(const ScanOptions& options, const std::atomic<bool>& stopToken) {
    const MonitorScope scope = MakeMonitorScope(options);
    liveExcludedPaths_ = scope.excludedPaths;
    liveStop_.store(&stopToken);
    {
        // Not complete until each monitor says how much it watches: an
        // initial watch walk can take seconds.
        std::lock_guard<std::mutex> lock(coverageMutex_);
        liveRoots_ = scope.roots;
        coverageByRoot_.assign(scope.roots.size(), MonitorCoverage{false, 0});
        liveChangesLost_ = false;  // a fresh session after a stop: nothing lost yet
        ReportMergedCoverageLocked();
    }
    const auto reportCoverage = [this](size_t rootIndex, const MonitorCoverage& coverage) {
        std::lock_guard<std::mutex> lock(coverageMutex_);
        coverageByRoot_[rootIndex] = coverage;
        ReportMergedCoverageLocked();
    };

    std::vector<std::unique_ptr<IChangeMonitor>> monitors;
    std::vector<std::thread> threads;
    monitors.reserve(scope.roots.size());
    threads.reserve(scope.roots.size());

    for (size_t rootIndex = 0; rootIndex < scope.roots.size(); ++rootIndex) {
        std::unique_ptr<IChangeMonitor> monitor = monitorFactory_(scope.roots[rootIndex]);
        if (!monitor) {
            // No backend for this root: nothing in it is watched.
            reportCoverage(rootIndex, MonitorCoverage{false, 0});
            continue;
        }
        IChangeMonitor* monitorPtr = monitor.get();
        monitors.push_back(std::move(monitor));
        threads.emplace_back([this, monitorPtr, rootIndex, &scope, &reportCoverage, &stopToken]() {
            MonitorRequest request;
            request.root = scope.roots[rootIndex];
            request.excludedPaths = scope.excludedPaths;
            // Each monitor applies only changes under its own root: fanotify
            // marks a whole filesystem, so with two roots on one filesystem
            // both monitors report every change.
            const MonitorScope rootScope{{scope.roots[rootIndex]}, scope.excludedPaths};
            request.onChange = [this, rootScope](const FileChangeEvent& event) {
                if (std::optional<FileChangeEvent> scoped = ScopeEvent(event, rootScope)) {
                    HandleLiveChange(*scoped);
                }
            };
            request.onCoverage = [rootIndex, &reportCoverage](const MonitorCoverage& coverage) {
                reportCoverage(rootIndex, coverage);
            };
            monitorPtr->StartMonitoring(request, stopToken);
            if (!stopToken.load()) {
                // The monitor gave up on its own (e.g. the root vanished, or
                // its backend failed to start): the root is unwatched now.
                reportCoverage(rootIndex, MonitorCoverage{false, 0});
            }
        });
    }

    for (std::thread& t : threads) {
        t.join();
    }
    liveStop_.store(nullptr);
}

void Indexer::ReportMergedCoverageLocked() {
    // One slot per root; each monitor overwrites its own and the merged view
    // (every root complete, folder counts summed) is reported under the lock
    // so the last status delivered is always the latest merge.
    MonitorCoverage merged;
    merged.complete = !liveChangesLost_;
    for (const MonitorCoverage& each : coverageByRoot_) {
        merged.complete = merged.complete && each.complete;
        merged.watchedDirectories += each.watchedDirectories;
    }
    ReportWatchingStatus(liveRoots_, merged);
}

void Indexer::HandleLiveChange(const FileChangeEvent& event) {
    std::lock_guard<std::mutex> lock(liveMutex_);
    if (!bufferingLive_) {
        ApplyChangeEvent(event);
        return;
    }
    if (liveBuffer_.size() < liveBufferLimit_) {
        liveBuffer_.push_back(event);
        return;
    }
    if (!lostThisRound_) {
        lostThisRound_ = true;
        std::lock_guard<std::mutex> coverageLock(coverageMutex_);
        liveChangesLost_ = true;
        ReportMergedCoverageLocked();
    }
}

void Indexer::BeginBufferingLiveChanges() {
    std::lock_guard<std::mutex> lock(liveMutex_);
    bufferingLive_ = true;
    lostThisRound_ = false;
}

bool Indexer::ReplayBufferedLiveChanges(bool rebuildCompleted) {
    // Drained in batches outside liveMutex_, so monitors reporting meanwhile
    // only append (and never wait on a long replay, which would let the
    // kernel's queue overflow). Buffering ends once the buffer is empty, so
    // every change lands after the older buffered ones.
    bool replayedAny = false;
    bool lostThisRound = false;
    for (;;) {
        std::vector<FileChangeEvent> batch;
        {
            std::lock_guard<std::mutex> lock(liveMutex_);
            if (liveBuffer_.empty()) {
                bufferingLive_ = false;
                lostThisRound = lostThisRound_;
                break;
            }
            batch.swap(liveBuffer_);
        }
        replayedAny = true;
        for (const FileChangeEvent& event : batch) {
            ApplyChangeEvent(event);
        }
    }
    std::lock_guard<std::mutex> coverageLock(coverageMutex_);
    // Only a completed rebuild catches up on changes lost earlier.
    const bool lost = rebuildCompleted ? lostThisRound : (liveChangesLost_ || lostThisRound);
    if (liveChangesLost_ != lost) {
        liveChangesLost_ = lost;
        ReportMergedCoverageLocked();
    }
    return replayedAny;
}

bool Indexer::LiveCoverageComplete() {
    std::lock_guard<std::mutex> lock(coverageMutex_);
    return !liveChangesLost_ &&
           std::all_of(coverageByRoot_.begin(), coverageByRoot_.end(),
                       [](const MonitorCoverage& coverage) { return coverage.complete; });
}

void Indexer::SetLiveChangeBufferLimit(size_t limit) {
    std::lock_guard<std::mutex> lock(liveMutex_);
    liveBufferLimit_ = limit;
}

void Indexer::ReportWatchingStatus(const std::vector<std::string>& roots,
                                   const MonitorCoverage& coverage) {
    if (!statusCallback_) {
        return;
    }
    IndexerStatus status;
    status.state = IndexerState::WatchingForChanges;
    status.message = "Watching for changes";
    status.locations = roots;
    status.liveCoverageComplete = coverage.complete;
    status.watchedDirectories = coverage.watchedDirectories;
    statusCallback_(status);
}

void Indexer::ApplyChangeEvent(const FileChangeEvent& event) {
    switch (event.type) {
        case FileChangeType::Removed:
            if (event.coversSubtree) {
                store_.RemoveEntriesUnderPath(event.path);
            } else {
                store_.ApplyRemove(event.path);
            }
            NotifyMutation();
            return;
        case FileChangeType::Renamed:
            if (event.coversSubtree) {
                // A folder's entries can't be carried over one by one without
                // a scan of the whole index per entry; drop the old subtree
                // and walk the new one, which also applies the exclusions to
                // where the folder landed.
                store_.RemoveEntriesUnderPath(event.oldPath);
                AddPathAndSubtree(event.path);
            } else if (!store_.ApplyRename(event.oldPath, event.path)) {
                // The old path was never indexed: index the new one as found.
                AddStatted(event.path);
            }
            NotifyMutation();
            return;
        case FileChangeType::Modified:
            // Pool entries are append-only (docs/adr/0006) -- there is no
            // "modify in place". Drop the stale record, then fall through to
            // the Added path to stat and add the fresh one.
            store_.ApplyRemove(event.path);
            [[fallthrough]];
        case FileChangeType::Added: {
            // fanotify/inotify report a bare path with no metadata attached
            // (indexed-plan.md §7.2); stat exactly that path. A new folder is
            // added as itself unless the event covers its subtree (a folder
            // moved in): a created folder's contents arrive as their own
            // events, so walking it here would add them twice.
            const bool added =
                event.coversSubtree ? AddPathAndSubtree(event.path) : AddStatted(event.path);
            // A Modified event always mutated (the ApplyRemove above); an
            // Added event only mutated if the path still exists.
            if (added || event.type == FileChangeType::Modified) {
                NotifyMutation();
            }
            return;
        }
    }
}

bool Indexer::AddStatted(const std::string& path) {
    const std::optional<FileEntry> entry = scanner_.StatPath(path);
    if (entry.has_value()) {
        store_.ApplyAdd(*entry);
    }
    return entry.has_value();
}

bool Indexer::AddPathAndSubtree(const std::string& path) {
    if (!AddStatted(path)) {
        return false;
    }
    ScanOptions options;
    options.rootPaths = {path};
    options.excludedPaths = liveExcludedPaths_;
    // Walked only where a scan would enter it: a snapshot moved in stays a
    // folder (docs/adr/0017).
    options.rootsAreSelected = false;
    // Stops with monitoring, so a large folder moved in never holds up a
    // stop (or the app's exit) until it has been walked.
    const std::atomic<bool> neverCancelled{false};
    const std::atomic<bool>* liveStop = liveStop_.load();
    scanner_.Scan(
        options, [this](const FileEntry& entry) { store_.ApplyAdd(entry); },
        [](uint64_t, const std::string&) {}, liveStop != nullptr ? *liveStop : neverCancelled);
    return true;
}

void Indexer::NotifyMutation() {
    if (mutationCallback_) {
        mutationCallback_();
    }
}

}  // namespace indexed
