#pragma once

#include "indexer/IChangeMonitor.h"
#include "indexer/IFileSystemScanner.h"
#include "storage/IIndexStore.h"
#include "storage/IndexSerializer.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace indexed {

// Indexer orchestration states (indexed-plan.md §7.7). Error is reserved for
// I/O or scan failures surfaced by future milestones (M4/M5 wire real
// scanner/monitor backends); nothing in M3's mock-driven paths reaches it.
enum class IndexerState { Idle, Scanning, LoadingIndex, WatchingForChanges, Error };

struct IndexerStatus {
    IndexerState state = IndexerState::Idle;
    std::string message;
    uint64_t filesIndexed = 0;
    std::vector<std::string> skippedPaths;
    std::vector<std::string> locations;
    uint64_t indexAgeSeconds = 0;
    // Set with WatchingForChanges: whether live monitoring covers every
    // indexed folder, merged across roots (docs/adr/0015), and how many
    // folders per-directory backends are watching.
    bool liveCoverageComplete = true;
    uint64_t watchedDirectories = 0;
};

using StatusCallback = std::function<void(const IndexerStatus&)>;

// Invoked once after ApplyChangeEvent has actually mutated the store in
// response to a live filesystem change (a file added, removed, renamed, or
// re-added after modification). Not fired when an event resolved to no
// store change (e.g. an Added path that no longer exists by the time it is
// re-scanned). The GUI uses this to refresh whatever query is currently on
// screen so live changes appear without a manual rebuild; core stays
// Qt-free by taking a plain std::function, exactly like StatusCallback.
using MutationCallback = std::function<void()>;

// Produces an IChangeMonitor for a given root. A real factory (M5) will
// choose FanotifyMonitor vs InotifyWatcher per indexed-plan.md §7.2's
// selection logic; Indexer itself stays agnostic and only depends on the
// IChangeMonitor interface.
using ChangeMonitorFactory =
    std::function<std::unique_ptr<IChangeMonitor>(const std::string& root)>;

// How Indexer reads and writes the on-disk index. Null members mean
// IndexSerializer::Load / IndexSerializer::Save (the unprivileged GUI; a
// failed save there is dropped -- the index is a rebuildable cache and the
// next rebuild rewrites it). The root helper supplies both: its access to the
// user's cache dir must go through the hardened Elevation primitives
// (docs/adr/0008), and it logs its own failures.
struct IndexFileIo {
    // Receives the complete file image (IndexSerializer::Serialize); returns
    // false if it could not be written.
    std::function<bool(const std::string& idxFilePath, const std::vector<char>& bytes)> save;
    std::function<IndexSerializer::LoadResult(const std::string& idxFilePath)> load;
};

// Orchestrates scanning, storage, and (M5) live monitoring, ported from
// winindex's Indexer (indexed-plan.md §7.7). Dependency-injected per §6:
// depends only on the IFileSystemScanner/IIndexStore/IChangeMonitor
// interfaces, never on a concrete scanner/monitor implementation, so it is
// fully unit-testable against mocks (tests/test_Indexer.cpp) before
// WalkScanner / FanotifyMonitor / InotifyWatcher exist.
class Indexer {
public:
    Indexer(IFileSystemScanner& scanner, IIndexStore& store, ChangeMonitorFactory monitorFactory,
            StatusCallback statusCallback = nullptr, MutationCallback mutationCallback = nullptr,
            IndexFileIo indexFileIo = {});

    // If !force and a valid, non-stale (age <= staleThresholdSeconds) index
    // exists at idxFilePath, loads it into the store (LoadingIndex -> Idle).
    // Otherwise scans options.rootPaths via the injected scanner, streams
    // discovered entries into the store (BeginWrite/AddEntry/EndWrite), sets
    // the store's build timestamp to nowNs, and saves the result to
    // idxFilePath (Scanning -> Idle). staleThresholdSeconds stands in for
    // Settings' ReindexIntervalHours (a sibling track not yet available to
    // M3, indexed-plan.md §7.7) as an explicit parameter instead.
    //
    // `cancelToken`, when given, is passed through to the scanner; a scan
    // cancelled through it leaves the live index and the file on disk as
    // they were (nothing is swapped in or saved). Returns false only then.
    bool StartIndexing(bool force, const ScanOptions& options, const std::string& idxFilePath,
                       uint64_t nowNs, uint64_t staleThresholdSeconds,
                       const std::atomic<bool>* cancelToken = nullptr);

    // Incremental add: scans just `paths` and adds each discovered entry via
    // IIndexStore::ApplyAdd (not a full rebuild). excludedPaths is honored
    // exactly as in a full scan -- an added root must not drag its excluded
    // subfolders into the index.
    // A scan cancelled through `cancelToken` stops early, leaving whatever it
    // had already added in the store; returns false only then.
    bool IndexPaths(const std::vector<std::string>& paths,
                    const std::vector<std::string>& excludedPaths = {},
                    const std::atomic<bool>* cancelToken = nullptr);

    // Incremental remove: marks every entry under each path deleted via
    // IIndexStore::RemoveEntriesUnderPath.
    void RemovePaths(const std::vector<std::string>& paths);

    // Saves the store's current pool to idxFilePath, stamping nowNs as the
    // new build timestamp. Callers use this after IndexPaths/RemovePaths so
    // a settings-driven incremental change survives restart -- otherwise the
    // next load-if-fresh StartIndexing would resurrect the pre-change index
    // from disk. Same precondition as StartIndexing's save: the caller must
    // ensure no concurrent writer is mutating the store (stop live
    // monitoring first).
    void PersistIndex(const std::string& idxFilePath, uint64_t nowNs);

    // Takes `folders` (canonical), just excluded by the user, out of the index
    // and its file at once, ahead of any rebuild. Does nothing and returns
    // false when no index was built or loaded yet: saving then would put an
    // empty index in place of the user's.
    bool HideFolders(const std::vector<std::string>& folders, const std::string& idxFilePath);

    // Drops what the user excludes from an index read from a file, which can be
    // older than the last change to Excluded folders.
    static void LeaveOutExcluded(IndexPool& pool, const std::vector<std::string>& excludedPaths);

    // Saves the store's current pool to idxFilePath keeping its existing
    // build timestamp, so live-monitoring changes reach the file without
    // making the index look freshly built: the index age is what triggers
    // the periodic full rebuild.
    // Safe to call while live monitoring is mutating the store.
    // Returns false if the save failed, so the caller can retry.
    bool PersistLiveChanges(const std::string& idxFilePath);

    // Obtains one IChangeMonitor per root of options (collapsed, canonical)
    // via the injected factory and starts each on its own background thread,
    // handing it the excluded folders; blocks (joining those threads) until
    // every monitor's StartMonitoring returns, i.e. until stopToken is set and
    // each backend's blocking loop exits. Each event is passed through
    // ScopeEvent (docs/adr/0015), so nothing outside the roots or inside an
    // excluded folder reaches ApplyChangeEvent. Monitors' coverage reports
    // are merged and reported as WatchingForChanges statuses.
    void StartLiveMonitoring(const ScanOptions& options, const std::atomic<bool>& stopToken);

    // Live changes during a rebuild of the same scope (docs/adr/0015): from
    // BeginBufferingLiveChanges until ReplayBufferedLiveChanges, changes the
    // monitors report are held instead of applied, so the rebuild's store
    // swap can't discard them. Replay applies them in order, after the swap,
    // and returns whether there were any. Past the buffer limit changes are
    // dropped and coverage is reported incomplete until a later round loses
    // none. Thread-safe with respect to the monitoring threads.
    void BeginBufferingLiveChanges();
    bool ReplayBufferedLiveChanges(bool rebuildCompleted);
    // Whether every root's monitor has reported complete coverage and no
    // live change has been lost since (docs/adr/0015).
    bool LiveCoverageComplete();
    void SetLiveChangeBufferLimit(size_t limit);

    // The "event -> store mutation" logic factored out so it is directly
    // unit-testable with hand-built FileChangeEvents against a mock
    // store/scanner, without needing a real IChangeMonitor or real
    // filesystem access: Added/Modified stat just event.path via the
    // injected IFileSystemScanner::StatPath to obtain a full FileEntry (a
    // directory is added as itself; its contents arrive as their own
    // events). A file rename carries the entry over. An event that covers a
    // subtree (a folder renamed, moved out or moved in) removes the old
    // subtree and walks the new one. Applies the event as given: scope
    // filtering happens in StartLiveMonitoring.
    void ApplyChangeEvent(const FileChangeEvent& event);

private:
    void ReportStatus(IndexerState state, std::string message, uint64_t filesIndexed,
                      std::vector<std::string> locations, uint64_t indexAgeSeconds);
    void ReportWatchingStatus(const std::vector<std::string>& roots,
                              const MonitorCoverage& coverage);
    // Requires coverageMutex_.
    void ReportMergedCoverageLocked();
    // A scoped live change: applied now, or held while buffering.
    void HandleLiveChange(const FileChangeEvent& event);
    void NotifyMutation();
    // Stats `path` and adds it; false if it no longer exists.
    bool AddStatted(const std::string& path);
    // AddStatted, then walks beneath `path` adding everything the live
    // exclusions allow, as a scan would.
    bool AddPathAndSubtree(const std::string& path);
    // Saves with the given build timestamp, or the store's current one when
    // none is given.
    bool SaveIndex(const std::string& idxFilePath, std::optional<uint64_t> buildTimestampNs);

    IFileSystemScanner& scanner_;
    IIndexStore& store_;
    ChangeMonitorFactory monitorFactory_;
    StatusCallback statusCallback_;
    MutationCallback mutationCallback_;
    IndexFileIo indexFileIo_;
    // The exclusions of the current StartLiveMonitoring call, for walking
    // folders moved into the tree. Set before any monitor thread starts.
    std::vector<std::string> liveExcludedPaths_;
    // The current StartLiveMonitoring call's stop token, for cutting short
    // the walk of a moved-in folder; null outside one.
    std::atomic<const std::atomic<bool>*> liveStop_{nullptr};

    // About 100,000 changes, a few tens of MB at most: enough for the
    // changes a rebuild of a large tree sees, bounded so a storm can't
    // exhaust memory.
    static constexpr size_t kDefaultLiveBufferLimit = 100'000;
    std::mutex liveMutex_;  // guards the buffer and serializes applying changes
    bool bufferingLive_ = false;
    bool lostThisRound_ = false;
    size_t liveBufferLimit_ = kDefaultLiveBufferLimit;
    std::vector<FileChangeEvent> liveBuffer_;

    std::mutex coverageMutex_;  // guards the coverage state below
    std::vector<std::string> liveRoots_;
    std::vector<MonitorCoverage> coverageByRoot_;
    bool liveChangesLost_ = false;
};

}  // namespace indexed
