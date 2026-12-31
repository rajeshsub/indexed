#include <gtest/gtest.h>
#include <stdlib.h>

#include "FsFixtures.h"
#include "indexer/Indexer.h"
#include "indexer/WalkScanner.h"
#include "mocks/MockChangeMonitor.h"
#include "mocks/MockFileSystemScanner.h"
#include "mocks/MockIndexStore.h"
#include "storage/IndexSerializer.h"
#include "storage/IndexStore.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using ::testing::_;
using ::testing::AtLeast;
using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::Invoke;
using ::testing::NiceMock;
using ::testing::Return;
using ::testing::ReturnRef;

using indexed::FileChangeEvent;
using indexed::FileChangeType;
using indexed::FileEntry;
using indexed::IChangeMonitor;
using indexed::Indexer;
using indexed::IndexerState;
using indexed::IndexerStatus;
using indexed::IndexPool;
using indexed::IndexSerializer;
using indexed::MockChangeMonitor;
using indexed::MockFileSystemScanner;
using indexed::MockIndexStore;
using indexed::MonitorCoverage;
using indexed::MonitorRequest;
using indexed::ScanOptions;

namespace {

FileEntry MakeEntry(std::string name, std::string path, uint64_t size = 1,
                    uint64_t lastModified = 1, uint32_t attributes = 0) {
    FileEntry entry;
    entry.name = std::move(name);
    entry.path = std::move(path);
    entry.size = size;
    entry.lastModified = lastModified;
    entry.attributes = attributes;
    return entry;
}

ScanOptions Options(std::vector<std::string> roots, std::vector<std::string> excluded = {}) {
    ScanOptions options;
    options.rootPaths = std::move(roots);
    options.excludedPaths = std::move(excluded);
    return options;
}

std::string TempFilePath(const std::string& name) {
    return ::testing::TempDir() + "indexed_test_indexer_" + name + ".idx";
}

// Backs a NiceMock<MockIndexStore> with a real IndexPool so tests can assert
// on what actually ends up staged/saved, not just that a method was called.
// BeginWrite/AddEntry/EndWrite/GetPool/GetSearchMutex are delegated to
// `pool`/`mutex`; everything else keeps its default gmock no-op unless a
// test overrides it. GetSearchMutex must be wired -- StartIndexing holds it
// for the duration of IndexSerializer::Save (see Indexer.cpp), since Save
// reads GetPool()'s backing vectors without its own locking.
void WireRealBackingPool(NiceMock<MockIndexStore>& store, IndexPool& pool,
                         std::shared_mutex& mutex) {
    ON_CALL(store, BeginWrite()).WillByDefault(Invoke([&pool]() { pool = IndexPool(); }));
    ON_CALL(store, AddEntry(_)).WillByDefault(Invoke([&pool](const FileEntry& entry) {
        pool.AddEntry(entry);
    }));
    ON_CALL(store, GetPool()).WillByDefault(ReturnRef(pool));
    ON_CALL(store, GetSearchMutex()).WillByDefault(ReturnRef(mutex));
}

// A unique, canonical scratch directory, removed on destruction.
class ScratchDir {
public:
    ScratchDir() {
        std::string pattern = ::testing::TempDir() + "indexed_test_indexer_XXXXXX";
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        const char* made = mkdtemp(buffer.data());
        path_ = made != nullptr ? std::filesystem::canonical(made).string() : std::string();
    }
    ~ScratchDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;
    const std::string& Path() const { return path_; }

private:
    std::string path_;
};

void WriteText(const std::string& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

// The live entry at `path` in a real store, if any.
std::optional<IndexPool::EntryView> Live(const indexed::IndexStore& store,
                                         const std::string& path) {
    const std::optional<size_t> index = store.GetPool().FindByPath(path);
    if (!index.has_value()) {
        return std::nullopt;
    }
    return store.GetPool().GetEntry(*index);
}

// Live entries at or beneath `dir`.
size_t LiveCountUnder(const indexed::IndexStore& store, const std::string& dir) {
    const IndexPool& pool = store.GetPool();
    size_t count = 0;
    for (size_t i = 0; i < pool.Count(); ++i) {
        const std::string_view path = pool.GetEntry(i).path;
        if (!pool.IsDeleted(i) && (path == dir || path.starts_with(dir + "/"))) {
            ++count;
        }
    }
    return count;
}

// Parses a file image handed to an injected IndexFileIo::save.
IndexSerializer::LoadResult LoadFromBytes(const std::vector<char>& bytes) {
    const std::string path = TempFilePath("from_bytes");
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    IndexSerializer::LoadResult result = IndexSerializer::Load(path);
    std::remove(path.c_str());
    return result;
}

}  // namespace

TEST(Indexer, StartIndexingForceScansStreamsAndSaves) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    IndexPool backingPool;
    std::shared_mutex backingMutex;
    WireRealBackingPool(store, backingPool, backingMutex);

    const std::string idxPath = TempFilePath("force_scan");
    std::remove(idxPath.c_str());

    ScanOptions options;
    options.rootPaths = {"/home/user"};

    EXPECT_CALL(scanner, Scan(_, _, _, _))
        .WillOnce(Invoke([](const ScanOptions&, indexed::ScanCallback onEntry,
                            indexed::ProgressCallback onProgress, const std::atomic<bool>&) {
            onEntry(MakeEntry("a.txt", "/home/user/a.txt"));
            onEntry(MakeEntry("b.txt", "/home/user/b.txt"));
            onProgress(2, "/home/user");
        }));

    EXPECT_CALL(store, BeginWrite()).Times(1);
    EXPECT_CALL(store, AddEntry(_)).Times(2);
    EXPECT_CALL(store, EndWrite()).Times(1);
    EXPECT_CALL(store, SetBuildTimestamp(1'000'000ULL)).Times(1);
    EXPECT_CALL(store, GetLastMonitorStop()).WillRepeatedly(Return(0ULL));

    std::vector<IndexerStatus> statuses;
    std::mutex statusMutex;
    Indexer indexer(scanner, store, nullptr, [&](const IndexerStatus& status) {
        std::lock_guard<std::mutex> lock(statusMutex);
        statuses.push_back(status);
    });

    indexer.StartIndexing(/*force=*/true, options, idxPath, /*nowNs=*/1'000'000ULL,
                          /*staleThresholdSeconds=*/3600);

    ASSERT_FALSE(statuses.empty());
    EXPECT_EQ(statuses.front().state, IndexerState::Scanning);
    EXPECT_EQ(statuses.back().state, IndexerState::Idle);
    EXPECT_EQ(statuses.back().filesIndexed, 2u);

    // The saved file should round-trip the two scanned entries.
    IndexSerializer::LoadResult result = IndexSerializer::Load(idxPath);
    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.pool.Count(), 2u);
    EXPECT_EQ(result.buildTimestampNs, 1'000'000ULL);

    std::remove(idxPath.c_str());
}

TEST(Indexer, StartIndexingLoadsNonStaleOnDiskIndexInsteadOfScanning) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;

    const std::string idxPath = TempFilePath("load_fresh");
    IndexPool onDiskPool;
    onDiskPool.AddEntry(MakeEntry("existing.txt", "/home/user/existing.txt"));
    constexpr uint64_t kBuildTs = 1'000'000'000ULL;  // 1 second, in ns
    constexpr uint64_t kMonitorStopTs = 500'000'000ULL;
    ASSERT_TRUE(IndexSerializer::Save(idxPath, onDiskPool, kBuildTs, kMonitorStopTs));

    // now = build + 10s; threshold = 1 hour -> not stale.
    const uint64_t nowNs = kBuildTs + 10ULL * 1'000'000'000ULL;

    EXPECT_CALL(scanner, Scan(_, _, _, _)).Times(0);
    EXPECT_CALL(store, LoadPool(_, kBuildTs, kMonitorStopTs)).Times(1);

    std::vector<IndexerStatus> statuses;
    Indexer indexer(scanner, store, nullptr,
                    [&](const IndexerStatus& status) { statuses.push_back(status); });

    ScanOptions options;
    options.rootPaths = {"/home/user"};
    indexer.StartIndexing(/*force=*/false, options, idxPath, nowNs,
                          /*staleThresholdSeconds=*/3600);

    ASSERT_FALSE(statuses.empty());
    EXPECT_EQ(statuses.front().state, IndexerState::LoadingIndex);
    EXPECT_EQ(statuses.back().state, IndexerState::Idle);
    EXPECT_EQ(statuses.back().indexAgeSeconds, 10u);

    std::remove(idxPath.c_str());
}

TEST(Indexer, StartIndexingRescansWhenOnDiskIndexIsStale) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    IndexPool backingPool;
    std::shared_mutex backingMutex;
    WireRealBackingPool(store, backingPool, backingMutex);

    const std::string idxPath = TempFilePath("stale");
    IndexPool onDiskPool;
    onDiskPool.AddEntry(MakeEntry("old.txt", "/home/user/old.txt"));
    constexpr uint64_t kBuildTs = 1'000'000'000ULL;
    ASSERT_TRUE(IndexSerializer::Save(idxPath, onDiskPool, kBuildTs, 0));

    // now = build + 2 hours; threshold = 1 hour -> stale, must rescan.
    const uint64_t nowNs = kBuildTs + 2ULL * 3600ULL * 1'000'000'000ULL;

    EXPECT_CALL(scanner, Scan(_, _, _, _))
        .WillOnce(Invoke([](const ScanOptions&, indexed::ScanCallback onEntry,
                            indexed::ProgressCallback, const std::atomic<bool>&) {
            onEntry(MakeEntry("fresh.txt", "/home/user/fresh.txt"));
        }));
    EXPECT_CALL(store, LoadPool(_, _, _)).Times(0);
    EXPECT_CALL(store, GetLastMonitorStop()).WillRepeatedly(Return(0ULL));

    ScanOptions options;
    options.rootPaths = {"/home/user"};
    Indexer indexer(scanner, store, nullptr, nullptr);
    indexer.StartIndexing(/*force=*/false, options, idxPath, nowNs,
                          /*staleThresholdSeconds=*/3600);

    EXPECT_EQ(backingPool.Count(), 1u);
    std::remove(idxPath.c_str());
}

TEST(Indexer, StartIndexingScansWhenNoIndexFileExists) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    IndexPool backingPool;
    std::shared_mutex backingMutex;
    WireRealBackingPool(store, backingPool, backingMutex);

    const std::string idxPath = TempFilePath("missing");
    std::remove(idxPath.c_str());

    EXPECT_CALL(scanner, Scan(_, _, _, _))
        .WillOnce(
            Invoke([](const ScanOptions&, indexed::ScanCallback onEntry, indexed::ProgressCallback,
                      const std::atomic<bool>&) { onEntry(MakeEntry("a.txt", "/a.txt")); }));
    EXPECT_CALL(store, GetLastMonitorStop()).WillRepeatedly(Return(0ULL));

    ScanOptions options;
    options.rootPaths = {"/"};
    Indexer indexer(scanner, store, nullptr, nullptr);
    indexer.StartIndexing(/*force=*/false, options, idxPath, /*nowNs=*/1, 3600);

    EXPECT_EQ(backingPool.Count(), 1u);
    std::remove(idxPath.c_str());
}

TEST(Indexer, IndexPathsScansGivenPathsAndAppliesAdd) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;

    EXPECT_CALL(scanner, Scan(Field(&ScanOptions::rootPaths, ElementsAre("/mnt/usb")), _, _, _))
        .WillOnce(Invoke([](const ScanOptions&, indexed::ScanCallback onEntry,
                            indexed::ProgressCallback, const std::atomic<bool>&) {
            onEntry(MakeEntry("photo.jpg", "/mnt/usb/photo.jpg"));
            onEntry(MakeEntry("video.mp4", "/mnt/usb/video.mp4"));
        }));
    EXPECT_CALL(store, ApplyAdd(Field(&FileEntry::path, std::string("/mnt/usb/photo.jpg"))))
        .Times(1);
    EXPECT_CALL(store, ApplyAdd(Field(&FileEntry::path, std::string("/mnt/usb/video.mp4"))))
        .Times(1);

    Indexer indexer(scanner, store, nullptr, nullptr);
    indexer.IndexPaths({"/mnt/usb"});
}

TEST(Indexer, IndexPathsForwardsExcludedPathsToScanner) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;

    EXPECT_CALL(
        scanner,
        Scan(::testing::AllOf(Field(&ScanOptions::rootPaths, ElementsAre("/mnt/usb")),
                              Field(&ScanOptions::excludedPaths, ElementsAre("/mnt/usb/.cache"))),
             _, _, _))
        .Times(1);

    Indexer indexer(scanner, store, nullptr, nullptr);
    indexer.IndexPaths({"/mnt/usb"}, {"/mnt/usb/.cache"});
}

TEST(Indexer, PersistIndexSavesCurrentPoolAndStampsBuildTimestamp) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    IndexPool backingPool;
    backingPool.AddEntry(MakeEntry("kept.txt", "/mnt/usb/kept.txt"));
    std::shared_mutex backingMutex;
    ON_CALL(store, GetPool()).WillByDefault(ReturnRef(backingPool));
    ON_CALL(store, GetSearchMutex()).WillByDefault(ReturnRef(backingMutex));
    EXPECT_CALL(store, GetLastMonitorStop()).WillRepeatedly(Return(7ULL));
    EXPECT_CALL(store, SetBuildTimestamp(42'000'000'000ULL)).Times(1);

    const std::string idxPath = TempFilePath("persist_incremental");
    std::remove(idxPath.c_str());

    Indexer indexer(scanner, store, nullptr, nullptr);
    indexer.PersistIndex(idxPath, /*nowNs=*/42'000'000'000ULL);

    IndexSerializer::LoadResult result = IndexSerializer::Load(idxPath);
    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.pool.Count(), 1u);
    EXPECT_EQ(result.buildTimestampNs, 42'000'000'000ULL);
    EXPECT_EQ(result.lastMonitorStopNs, 7ULL);

    std::remove(idxPath.c_str());
}

TEST(Indexer, RemovePathsCallsRemoveEntriesUnderPathForEachPath) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;

    EXPECT_CALL(store, RemoveEntriesUnderPath(std::string_view("/mnt/usb"))).Times(1);
    EXPECT_CALL(store, RemoveEntriesUnderPath(std::string_view("/mnt/old"))).Times(1);

    Indexer indexer(scanner, store, nullptr, nullptr);
    indexer.RemovePaths({"/mnt/usb", "/mnt/old"});
}

TEST(Indexer, ApplyChangeEventAddedStatsPathAndAppliesEntry) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;

    EXPECT_CALL(scanner, Scan(_, _, _, _)).Times(0);
    EXPECT_CALL(scanner, StatPath(std::string("/home/user/new.txt")))
        .WillOnce(Return(MakeEntry("new.txt", "/home/user/new.txt", 42, 99)));
    EXPECT_CALL(store, ApplyAdd(Field(&FileEntry::path, std::string("/home/user/new.txt"))))
        .Times(1);

    Indexer indexer(scanner, store, nullptr, nullptr);
    FileChangeEvent event;
    event.type = FileChangeType::Added;
    event.path = "/home/user/new.txt";
    indexer.ApplyChangeEvent(event);
}

TEST(Indexer, ApplyChangeEventRemovedCallsApplyRemove) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;

    EXPECT_CALL(scanner, Scan(_, _, _, _)).Times(0);
    EXPECT_CALL(store, ApplyRemove(std::string_view("/home/user/gone.txt"))).Times(1);

    Indexer indexer(scanner, store, nullptr, nullptr);
    FileChangeEvent event;
    event.type = FileChangeType::Removed;
    event.path = "/home/user/gone.txt";
    indexer.ApplyChangeEvent(event);
}

TEST(Indexer, ApplyChangeEventRenamedCallsApplyRename) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;

    EXPECT_CALL(scanner, Scan(_, _, _, _)).Times(0);
    EXPECT_CALL(store, ApplyRename(std::string_view("/home/user/old.txt"),
                                   std::string_view("/home/user/new.txt")))
        .WillOnce(Return(true));
    // The store carried the entry over, metadata included: nothing to stat.
    EXPECT_CALL(scanner, StatPath(_)).Times(0);

    Indexer indexer(scanner, store, nullptr, nullptr);
    FileChangeEvent event;
    event.type = FileChangeType::Renamed;
    event.oldPath = "/home/user/old.txt";
    event.path = "/home/user/new.txt";
    indexer.ApplyChangeEvent(event);
}

TEST(Indexer, ApplyChangeEventModifiedRemovesStaleThenStatsAndAdds) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    ::testing::Sequence seq;

    EXPECT_CALL(store, ApplyRemove(std::string_view("/home/user/changed.txt"))).InSequence(seq);
    EXPECT_CALL(scanner, StatPath(std::string("/home/user/changed.txt")))
        .InSequence(seq)
        .WillOnce(Return(MakeEntry("changed.txt", "/home/user/changed.txt", 7, 8)));
    EXPECT_CALL(store, ApplyAdd(Field(&FileEntry::path, std::string("/home/user/changed.txt"))))
        .InSequence(seq);

    Indexer indexer(scanner, store, nullptr, nullptr);
    FileChangeEvent event;
    event.type = FileChangeType::Modified;
    event.path = "/home/user/changed.txt";
    indexer.ApplyChangeEvent(event);
}

TEST(Indexer, ApplyChangeEventFiresMutationCallbackOncePerAppliedChange) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    ON_CALL(scanner, StatPath(_))
        .WillByDefault(Return(MakeEntry("f.txt", "/home/user/f.txt", 1, 2)));

    int mutations = 0;
    Indexer indexer(scanner, store, nullptr, nullptr, [&mutations]() { ++mutations; });

    FileChangeEvent added;
    added.type = FileChangeType::Added;
    added.path = "/home/user/f.txt";
    indexer.ApplyChangeEvent(added);
    EXPECT_EQ(mutations, 1);

    FileChangeEvent removed;
    removed.type = FileChangeType::Removed;
    removed.path = "/home/user/f.txt";
    indexer.ApplyChangeEvent(removed);
    EXPECT_EQ(mutations, 2);

    FileChangeEvent renamed;
    renamed.type = FileChangeType::Renamed;
    renamed.oldPath = "/home/user/f.txt";
    renamed.path = "/home/user/g.txt";
    indexer.ApplyChangeEvent(renamed);
    EXPECT_EQ(mutations, 3);
}

// C5
TEST(Indexer, ApplyChangeEventAddedDoesNotFireMutationCallbackWhenThePathVanished) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    // The path is gone by the time it is stat'ed.
    EXPECT_CALL(scanner, StatPath(std::string("/home/user/ghost.txt")))
        .WillOnce(Return(std::nullopt));
    EXPECT_CALL(store, ApplyAdd(_)).Times(0);

    int mutations = 0;
    Indexer indexer(scanner, store, nullptr, nullptr, [&mutations]() { ++mutations; });

    FileChangeEvent added;
    added.type = FileChangeType::Added;
    added.path = "/home/user/ghost.txt";
    indexer.ApplyChangeEvent(added);

    EXPECT_EQ(mutations, 0);
}

TEST(Indexer, StartLiveMonitoringStartsOneMonitorPerRootWithCorrectRoot) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;

    std::mutex requestedRootsMutex;
    std::vector<std::string> requestedRoots;

    Indexer indexer(
        scanner, store,
        [&](const std::string& root) -> std::unique_ptr<IChangeMonitor> {
            {
                std::lock_guard<std::mutex> lock(requestedRootsMutex);
                requestedRoots.push_back(root);
            }
            auto monitor = std::make_unique<NiceMock<MockChangeMonitor>>();
            EXPECT_CALL(*monitor, StartMonitoring(Field(&MonitorRequest::root, root), _)).Times(1);
            return monitor;
        },
        nullptr);

    std::atomic<bool> stopToken{true};
    indexer.StartLiveMonitoring(Options({"/mnt/a", "/mnt/b"}), stopToken);

    std::lock_guard<std::mutex> lock(requestedRootsMutex);
    ASSERT_EQ(requestedRoots.size(), 2u);
    EXPECT_NE(std::find(requestedRoots.begin(), requestedRoots.end(), "/mnt/a"),
              requestedRoots.end());
    EXPECT_NE(std::find(requestedRoots.begin(), requestedRoots.end(), "/mnt/b"),
              requestedRoots.end());
}

TEST(Indexer, StartLiveMonitoringAppliesEventsDeliveredByTheMonitor) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;

    EXPECT_CALL(store, ApplyRemove(std::string_view("/mnt/a/deleted.txt"))).Times(1);

    Indexer indexer(
        scanner, store,
        [](const std::string&) -> std::unique_ptr<IChangeMonitor> {
            auto monitor = std::make_unique<NiceMock<MockChangeMonitor>>();
            ON_CALL(*monitor, StartMonitoring(_, _))
                .WillByDefault(Invoke([](const MonitorRequest& request, const std::atomic<bool>&) {
                    FileChangeEvent event;
                    event.type = FileChangeType::Removed;
                    event.path = "/mnt/a/deleted.txt";
                    request.onChange(event);
                }));
            return monitor;
        },
        nullptr);

    std::atomic<bool> stopToken{true};
    indexer.StartLiveMonitoring(Options({"/mnt/a"}), stopToken);
}

TEST(Indexer, StartLiveMonitoringAppliesABurstOfEventsInOrderWithoutDroppingAny) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    ON_CALL(scanner, StatPath(_)).WillByDefault(Invoke([](const std::string& path) {
        return std::optional<FileEntry>(MakeEntry(path, path));
    }));

    std::mutex callMutex;
    std::vector<std::string> appliedOps;
    ON_CALL(store, ApplyAdd(_)).WillByDefault(Invoke([&](const FileEntry& entry) {
        std::lock_guard<std::mutex> lock(callMutex);
        appliedOps.push_back("add:" + entry.path);
    }));
    ON_CALL(store, ApplyRemove(_)).WillByDefault(Invoke([&](std::string_view path) {
        std::lock_guard<std::mutex> lock(callMutex);
        appliedOps.push_back("remove:" + std::string(path));
    }));
    ON_CALL(store, ApplyRename(_, _))
        .WillByDefault(Invoke([&](std::string_view oldPath, std::string_view newPath) {
            std::lock_guard<std::mutex> lock(callMutex);
            appliedOps.push_back("rename:" + std::string(oldPath) + "->" + std::string(newPath));
            return true;
        }));

    int mutations = 0;
    std::mutex mutationMutex;

    // A burst: several distinct events delivered back-to-back by one monitor
    // callback invocation, as a real fanotify/inotify backend could deliver
    // after coalescing a flurry of filesystem activity (e.g. an rsync or a
    // git checkout touching many files at once). Every event must still be
    // applied, in delivery order, none dropped.
    Indexer indexer(
        scanner, store,
        [](const std::string&) -> std::unique_ptr<IChangeMonitor> {
            auto monitor = std::make_unique<NiceMock<MockChangeMonitor>>();
            ON_CALL(*monitor, StartMonitoring(_, _))
                .WillByDefault(Invoke([](const MonitorRequest& request, const std::atomic<bool>&) {
                    const indexed::ChangeCallback& onChange = request.onChange;
                    FileChangeEvent added1;
                    added1.type = FileChangeType::Added;
                    added1.path = "/mnt/a/one.txt";
                    onChange(added1);

                    FileChangeEvent added2;
                    added2.type = FileChangeType::Added;
                    added2.path = "/mnt/a/two.txt";
                    onChange(added2);

                    FileChangeEvent renamed;
                    renamed.type = FileChangeType::Renamed;
                    renamed.oldPath = "/mnt/a/one.txt";
                    renamed.path = "/mnt/a/one-renamed.txt";
                    onChange(renamed);

                    FileChangeEvent removed;
                    removed.type = FileChangeType::Removed;
                    removed.path = "/mnt/a/two.txt";
                    onChange(removed);
                }));
            return monitor;
        },
        /*statusCallback=*/nullptr,
        [&mutations, &mutationMutex]() {
            std::lock_guard<std::mutex> lock(mutationMutex);
            ++mutations;
        });

    std::atomic<bool> stopToken{true};
    indexer.StartLiveMonitoring(Options({"/mnt/a"}), stopToken);

    std::lock_guard<std::mutex> lock(callMutex);
    ASSERT_EQ(appliedOps.size(), 4u);
    EXPECT_EQ(appliedOps[0], "add:/mnt/a/one.txt");
    EXPECT_EQ(appliedOps[1], "add:/mnt/a/two.txt");
    EXPECT_EQ(appliedOps[2], "rename:/mnt/a/one.txt->/mnt/a/one-renamed.txt");
    EXPECT_EQ(appliedOps[3], "remove:/mnt/a/two.txt");
    EXPECT_EQ(mutations, 4);
}

// B7
TEST(Indexer, StartLiveMonitoringHandsEachMonitorItsRootAndTheExclusions) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;

    std::mutex requestsMutex;
    std::vector<MonitorRequest> requests;
    Indexer indexer(
        scanner, store,
        [&](const std::string&) -> std::unique_ptr<IChangeMonitor> {
            auto monitor = std::make_unique<NiceMock<MockChangeMonitor>>();
            ON_CALL(*monitor, StartMonitoring(_, _))
                .WillByDefault(Invoke([&](const MonitorRequest& request, const std::atomic<bool>&) {
                    std::lock_guard<std::mutex> lock(requestsMutex);
                    requests.push_back(request);
                }));
            return monitor;
        },
        nullptr);

    std::atomic<bool> stopToken{true};
    indexer.StartLiveMonitoring(
        Options({"/no-such-root/a", "/no-such-root/b"}, {"/no-such-root/a/.cache"}), stopToken);

    std::lock_guard<std::mutex> lock(requestsMutex);
    ASSERT_EQ(requests.size(), 2u);
    for (const MonitorRequest& request : requests) {
        EXPECT_TRUE(request.root == "/no-such-root/a" || request.root == "/no-such-root/b");
        EXPECT_EQ(request.excludedPaths, std::vector<std::string>{"/no-such-root/a/.cache"});
        EXPECT_TRUE(static_cast<bool>(request.onChange));
        EXPECT_TRUE(static_cast<bool>(request.onCoverage));
    }
}

// B8
TEST(Indexer, StartLiveMonitoringAppliesOnlyEventsInsideTheScope) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    EXPECT_CALL(store, ApplyRemove(std::string_view("/no-such-root/a/docs/x.txt"))).Times(1);
    EXPECT_CALL(store, ApplyRemove(std::string_view("/no-such-root/a/.cache/y.bin"))).Times(0);
    EXPECT_CALL(store, ApplyRemove(std::string_view("/var/log/z.log"))).Times(0);

    int mutations = 0;
    Indexer indexer(
        scanner, store,
        [](const std::string&) -> std::unique_ptr<IChangeMonitor> {
            auto monitor = std::make_unique<NiceMock<MockChangeMonitor>>();
            ON_CALL(*monitor, StartMonitoring(_, _))
                .WillByDefault(Invoke([](const MonitorRequest& request, const std::atomic<bool>&) {
                    request.onChange(FileChangeEvent{FileChangeType::Removed,
                                                     "/no-such-root/a/.cache/y.bin", ""});
                    request.onChange(
                        FileChangeEvent{FileChangeType::Removed, "/var/log/z.log", ""});
                    request.onChange(
                        FileChangeEvent{FileChangeType::Removed, "/no-such-root/a/docs/x.txt", ""});
                }));
            return monitor;
        },
        nullptr, [&mutations]() { ++mutations; });

    std::atomic<bool> stopToken{true};
    indexer.StartLiveMonitoring(Options({"/no-such-root/a"}, {"/no-such-root/a/.cache"}),
                                stopToken);
    EXPECT_EQ(mutations, 1);
}

// B9
TEST(Indexer, MonitorCoverageIsMergedIntoTheWatchingStatus) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;

    std::mutex statusMutex;
    std::vector<IndexerStatus> watching;
    Indexer indexer(
        scanner, store,
        [](const std::string& root) -> std::unique_ptr<IChangeMonitor> {
            auto monitor = std::make_unique<NiceMock<MockChangeMonitor>>();
            const bool partial = root == "/no-such-root/a";
            ON_CALL(*monitor, StartMonitoring(_, _))
                .WillByDefault(
                    Invoke([partial](const MonitorRequest& request, const std::atomic<bool>&) {
                        MonitorCoverage coverage;
                        coverage.complete = !partial;
                        coverage.watchedDirectories = partial ? 3 : 5;
                        request.onCoverage(coverage);
                    }));
            return monitor;
        },
        [&](const IndexerStatus& status) {
            if (status.state == IndexerState::WatchingForChanges) {
                std::lock_guard<std::mutex> lock(statusMutex);
                watching.push_back(status);
            }
        });

    std::atomic<bool> stopToken{true};
    indexer.StartLiveMonitoring(Options({"/no-such-root/a", "/no-such-root/b"}), stopToken);

    std::lock_guard<std::mutex> lock(statusMutex);
    ASSERT_GE(watching.size(), 2u);
    EXPECT_FALSE(watching.back().liveCoverageComplete);
    EXPECT_EQ(watching.back().watchedDirectories, 8u);
}

// C4 (gaps.md #13): a new directory is added as itself, once, with no walk of
// its contents (they arrive as their own events), using the real scanner.
TEST(Indexer, ApplyChangeEventAddedDirectoryAddsExactlyThatDirectory) {
    ScratchDir scratch;
    ASSERT_FALSE(scratch.Path().empty());
    const std::string dir = scratch.Path() + "/newdir";
    std::filesystem::create_directories(dir + "/sub/deeper");
    for (const char* name : {"a.txt", "sub/b.txt", "sub/deeper/c.txt"}) {
        std::ofstream(dir + "/" + name) << "x";
    }

    indexed::WalkScanner scanner;
    NiceMock<MockIndexStore> store;
    std::vector<FileEntry> added;
    ON_CALL(store, ApplyAdd(_)).WillByDefault(Invoke([&](const FileEntry& entry) {
        added.push_back(entry);
    }));

    Indexer indexer(scanner, store, nullptr, nullptr);
    indexer.ApplyChangeEvent(FileChangeEvent{FileChangeType::Added, dir, ""});

    ASSERT_EQ(added.size(), 1u);
    EXPECT_EQ(added[0].path, dir);
    EXPECT_NE(added[0].attributes & indexed::kAttrDirectory, 0u);
}

TEST(Indexer, ApplyChangeEventDuringConcurrentForceRescanBothCompleteWithoutCorruption) {
    // Index reload (a force rescan, e.g. triggered by SIGUSR1 or a
    // stale-index rebuild) can run concurrently with live-monitoring
    // mutations arriving on another thread, since StartIndexing and
    // ApplyChangeEvent are invoked from different threads in the real
    // FanotifyMonitor/InotifyWatcher-backed app. Both must complete without
    // crashing or corrupting the backing store; the real IndexStore's
    // shared_mutex is what's actually under test here (Indexer itself just
    // forwards calls), so this wires a real store instead of a mock.
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> mockStore;
    indexed::IndexStore realStore;

    ON_CALL(mockStore, ApplyAdd(_)).WillByDefault(Invoke([&](const FileEntry& entry) {
        realStore.ApplyAdd(entry);
    }));
    ON_CALL(mockStore, ApplyRemove(_)).WillByDefault(Invoke([&](std::string_view path) {
        realStore.ApplyRemove(path);
    }));
    ON_CALL(mockStore, BeginWrite()).WillByDefault(Invoke([&]() { realStore.BeginWrite(); }));
    ON_CALL(mockStore, AddEntry(_)).WillByDefault(Invoke([&](const FileEntry& entry) {
        realStore.AddEntry(entry);
    }));
    ON_CALL(mockStore, EndWrite()).WillByDefault(Invoke([&]() { realStore.EndWrite(); }));
    ON_CALL(mockStore, GetPool()).WillByDefault(Invoke([&]() -> const IndexPool& {
        return realStore.GetPool();
    }));
    ON_CALL(mockStore, GetSearchMutex()).WillByDefault(Invoke([&]() -> std::shared_mutex& {
        return realStore.GetSearchMutex();
    }));
    ON_CALL(mockStore, SetBuildTimestamp(_)).WillByDefault(Invoke([&](uint64_t ts) {
        realStore.SetBuildTimestamp(ts);
    }));
    ON_CALL(mockStore, GetLastMonitorStop()).WillByDefault(Invoke([&]() {
        return realStore.GetLastMonitorStop();
    }));

    ON_CALL(scanner, Scan(_, _, _, _))
        .WillByDefault(Invoke([](const ScanOptions& options, indexed::ScanCallback onEntry,
                                 indexed::ProgressCallback onProgress, const std::atomic<bool>&) {
            for (const std::string& root : options.rootPaths) {
                onEntry(MakeEntry(root, root));
            }
            onProgress(options.rootPaths.size(), "scan");
        }));
    ON_CALL(scanner, StatPath(_)).WillByDefault(Invoke([](const std::string& path) {
        return std::optional<FileEntry>(MakeEntry(path, path));
    }));

    Indexer indexer(scanner, mockStore, nullptr, nullptr);

    const std::string idxPath = TempFilePath("concurrent_reload");
    std::remove(idxPath.c_str());

    ScanOptions options;
    options.rootPaths = {"/home/user/rescan_root"};

    std::atomic<bool> stop{false};
    std::thread rescanThread([&]() {
        for (int i = 0; i < 20 && !stop.load(); ++i) {
            indexer.StartIndexing(/*force=*/true, options, idxPath, /*nowNs=*/1'000'000ULL + i,
                                  /*staleThresholdSeconds=*/3600);
        }
    });

    std::thread mutateThread([&]() {
        for (int i = 0; i < 200; ++i) {
            FileChangeEvent added;
            added.type = FileChangeType::Added;
            added.path = "/home/user/live" + std::to_string(i) + ".txt";
            indexer.ApplyChangeEvent(added);
        }
    });

    mutateThread.join();
    stop.store(true);
    rescanThread.join();

    std::remove(idxPath.c_str());
    // No crash/UB (caught by ASan/tsan in the pre-push build+ctest gate) is
    // the primary assertion; this final check just confirms the store is
    // still in a usable state afterward.
    EXPECT_NO_THROW({ [[maybe_unused]] size_t count = realStore.GetPool().Count(); });
}

// Regression: a root removed via Settings (RemovePaths + PersistIndex) must
// stay removed after the next launch's load-if-fresh StartIndexing, e.g. a
// VeraCrypt volume indexed at /media/veracrypt6 and later remounted and
// re-added at /media/veracrypt10 must not show up under both mount points.
TEST(Indexer, RemovedRootStaysRemovedAfterPersistAndReload) {
    NiceMock<MockFileSystemScanner> scanner;
    indexed::IndexStore store;

    const std::string idxPath = TempFilePath("removed_root_reload");
    std::remove(idxPath.c_str());

    EXPECT_CALL(scanner, Scan(_, _, _, _))
        .WillOnce(Invoke([](const ScanOptions&, indexed::ScanCallback onEntry,
                            indexed::ProgressCallback, const std::atomic<bool>&) {
            onEntry(MakeEntry("veracrypt6", "/media/veracrypt6", 0, 1, indexed::kAttrDirectory));
            onEntry(MakeEntry("photo.jpg", "/media/veracrypt6/photo.jpg"));
        }))
        .WillOnce(Invoke([](const ScanOptions&, indexed::ScanCallback onEntry,
                            indexed::ProgressCallback, const std::atomic<bool>&) {
            onEntry(MakeEntry("photo.jpg", "/media/veracrypt10/photo.jpg"));
        }));

    Indexer indexer(scanner, store, nullptr, nullptr);
    ScanOptions options;
    options.rootPaths = {"/media/veracrypt6"};
    indexer.StartIndexing(/*force=*/true, options, idxPath, /*nowNs=*/1'000'000'000ULL,
                          /*staleThresholdSeconds=*/3600);

    indexer.RemovePaths({"/media/veracrypt6"});
    indexer.IndexPaths({"/media/veracrypt10"});
    indexer.PersistIndex(idxPath, /*nowNs=*/2'000'000'000ULL);

    indexed::IndexStore reloaded;
    Indexer nextLaunch(scanner, reloaded, nullptr, nullptr);
    options.rootPaths = {"/media/veracrypt10"};
    nextLaunch.StartIndexing(/*force=*/false, options, idxPath, /*nowNs=*/3'000'000'000ULL,
                             /*staleThresholdSeconds=*/3600);

    std::vector<std::string> livePaths;
    const IndexPool& pool = reloaded.GetPool();
    for (size_t i = 0; i < pool.Count(); ++i) {
        if (!pool.IsDeleted(i)) {
            livePaths.emplace_back(pool.GetEntry(i).path);
        }
    }
    EXPECT_THAT(livePaths, ElementsAre("/media/veracrypt10/photo.jpg"));

    std::remove(idxPath.c_str());
}

// The root helper can't use the default path-based save (docs/adr/0008), so
// both save sites must route through an injected IndexFileIo::save when one
// is given, and must not also write the path themselves.
TEST(Indexer, StartIndexingAndPersistIndexUseInjectedSave) {
    NiceMock<MockFileSystemScanner> scanner;
    indexed::IndexStore store;

    const std::string idxPath = TempFilePath("injected_saver");
    std::remove(idxPath.c_str());

    ON_CALL(scanner, Scan(_, _, _, _))
        .WillByDefault(Invoke(
            [](const ScanOptions&, indexed::ScanCallback onEntry, indexed::ProgressCallback,
               const std::atomic<bool>&) { onEntry(MakeEntry("a.txt", "/home/user/a.txt")); }));

    struct SaveCall {
        std::string path;
        uint64_t count = 0;
        uint64_t buildTimestampNs = 0;
    };
    std::vector<SaveCall> calls;
    indexed::IndexFileIo io;
    io.save = [&calls](const std::string& path, const std::vector<char>& bytes) {
        const IndexSerializer::LoadResult saved = LoadFromBytes(bytes);
        calls.push_back({path, saved.pool.Count(), saved.buildTimestampNs});
        return true;
    };
    Indexer indexer(scanner, store, nullptr, nullptr, nullptr, io);

    ScanOptions options;
    options.rootPaths = {"/home/user"};
    indexer.StartIndexing(/*force=*/true, options, idxPath, /*nowNs=*/5ULL,
                          /*staleThresholdSeconds=*/3600);
    indexer.PersistIndex(idxPath, /*nowNs=*/9ULL);

    ASSERT_EQ(calls.size(), 2u);
    EXPECT_EQ(calls[0].path, idxPath);
    EXPECT_EQ(calls[0].count, 1u);
    EXPECT_EQ(calls[0].buildTimestampNs, 5ULL);
    EXPECT_EQ(calls[1].path, idxPath);
    EXPECT_EQ(calls[1].buildTimestampNs, 9ULL);
    EXPECT_FALSE(IndexSerializer::Load(idxPath).success);

    std::remove(idxPath.c_str());
}

// Same for the load-if-fresh path: the helper must never open the index by a
// plain path as root (a FIFO or device planted there would hang or be
// opened by root), so StartIndexing must load through IndexFileIo::load.
TEST(Indexer, StartIndexingLoadsThroughInjectedLoad) {
    NiceMock<MockFileSystemScanner> scanner;
    indexed::IndexStore store;
    EXPECT_CALL(scanner, Scan(_, _, _, _)).Times(0);

    std::vector<std::string> loadedPaths;
    indexed::IndexFileIo io;
    io.load = [&loadedPaths](const std::string& path) {
        loadedPaths.push_back(path);
        IndexSerializer::LoadResult result;
        result.success = true;
        result.pool.AddEntry(MakeEntry("cached.txt", "/home/user/cached.txt"));
        result.buildTimestampNs = 1'000'000'000ULL;
        return result;
    };
    Indexer indexer(scanner, store, nullptr, nullptr, nullptr, io);

    ScanOptions options;
    options.rootPaths = {"/home/user"};
    indexer.StartIndexing(/*force=*/false, options, "/some/indexed.idx",
                          /*nowNs=*/2'000'000'000ULL, /*staleThresholdSeconds=*/3600);

    EXPECT_THAT(loadedPaths, ElementsAre("/some/indexed.idx"));
    ASSERT_EQ(store.GetPool().Count(), 1u);
    EXPECT_EQ(store.GetPool().GetEntry(0).path, "/home/user/cached.txt");
}

// Live-monitoring changes in the root helper must reach the file the GUI
// reloads, but must not reset the index age: that age is what triggers the
// periodic full rebuild (docs/adr/0007).
TEST(Indexer, PersistLiveChangesSavesCurrentPoolKeepingBuildTimestamp) {
    NiceMock<MockFileSystemScanner> scanner;
    indexed::IndexStore store;
    store.SetBuildTimestamp(123'000'000'000ULL);
    store.SetLastMonitorStop(7ULL);
    store.ApplyAdd(MakeEntry("new.txt", "/home/user/new.txt"));

    const std::string idxPath = TempFilePath("persist_live");
    std::remove(idxPath.c_str());

    Indexer indexer(scanner, store, nullptr, nullptr);
    indexer.PersistLiveChanges(idxPath);

    IndexSerializer::LoadResult result = IndexSerializer::Load(idxPath);
    ASSERT_TRUE(result.success);
    ASSERT_EQ(result.pool.Count(), 1u);
    EXPECT_EQ(result.pool.GetEntry(0).path, "/home/user/new.txt");
    EXPECT_EQ(result.buildTimestampNs, 123'000'000'000ULL);
    EXPECT_EQ(result.lastMonitorStopNs, 7ULL);
    EXPECT_EQ(store.GetBuildTimestamp(), 123'000'000'000ULL);

    std::remove(idxPath.c_str());
}

// Writing and fsyncing a large index can take a while; live-monitoring
// mutations need the exclusive lock, so the write must happen after the
// shared lock taken for serializing has been released.
TEST(Indexer, SavesWithoutHoldingTheSearchLock) {
    NiceMock<MockFileSystemScanner> scanner;
    indexed::IndexStore store;
    store.ApplyAdd(MakeEntry("a.txt", "/home/user/a.txt"));

    std::vector<bool> lockFreeDuringSave;
    indexed::IndexFileIo io;
    io.save = [&](const std::string&, const std::vector<char>&) {
        std::unique_lock<std::shared_mutex> lock(store.GetSearchMutex(), std::try_to_lock);
        lockFreeDuringSave.push_back(lock.owns_lock());
        return true;
    };
    Indexer indexer(scanner, store, nullptr, nullptr, nullptr, io);

    indexer.PersistIndex("/unused/indexed.idx", /*nowNs=*/5ULL);
    indexer.PersistLiveChanges("/unused/indexed.idx");

    EXPECT_THAT(lockFreeDuringSave, ElementsAre(true, true));
}

// The helper re-marks the index dirty when a live save fails, so the change
// is retried instead of waiting for the next one.
TEST(Indexer, PersistLiveChangesReportsWhetherTheSaveSucceeded) {
    NiceMock<MockFileSystemScanner> scanner;
    indexed::IndexStore store;
    bool saveSucceeds = false;
    indexed::IndexFileIo io;
    io.save = [&saveSucceeds](const std::string&, const std::vector<char>&) {
        return saveSucceeds;
    };
    Indexer indexer(scanner, store, nullptr, nullptr, nullptr, io);

    EXPECT_FALSE(indexer.PersistLiveChanges("/unused/indexed.idx"));
    saveSucceeds = true;
    EXPECT_TRUE(indexer.PersistLiveChanges("/unused/indexed.idx"));
}

// A rebuild superseded by a newer request is cancelled (ADR 0014); the
// cancelled scan must leave the live index and the file on disk untouched.
TEST(Indexer, CancelledScanNeitherSwapsInNorSaves) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    IndexPool backingPool;
    std::shared_mutex backingMutex;
    WireRealBackingPool(store, backingPool, backingMutex);

    std::atomic<bool> cancel{false};
    EXPECT_CALL(scanner, Scan(_, _, _, _))
        .WillOnce(Invoke([&cancel](const ScanOptions&, indexed::ScanCallback onEntry,
                                   indexed::ProgressCallback, const std::atomic<bool>& token) {
            onEntry(MakeEntry("partial.txt", "/home/user/partial.txt"));
            cancel.store(true);  // a newer request arrives mid-scan
            EXPECT_TRUE(token.load());
        }));
    EXPECT_CALL(store, EndWrite()).Times(0);
    EXPECT_CALL(store, AbortWrite()).Times(1);  // the partial pool is freed right away
    EXPECT_CALL(store, SetBuildTimestamp(_)).Times(0);

    int saves = 0;
    indexed::IndexFileIo io;
    io.save = [&saves](const std::string&, const std::vector<char>&) {
        ++saves;
        return true;
    };
    Indexer indexer(scanner, store, nullptr, nullptr, nullptr, io);

    ScanOptions options;
    options.rootPaths = {"/home/user"};
    EXPECT_FALSE(indexer.StartIndexing(/*force=*/true, options, "/unused/indexed.idx",
                                       /*nowNs=*/5ULL, /*staleThresholdSeconds=*/3600, &cancel));
    EXPECT_EQ(saves, 0);
}

// B10 (gaps.md #17): a renamed file keeps its size and dates; it used to
// come back as a 0 B entry.
TEST(Indexer, RenamedFileKeepsItsSizeAndDates) {
    ScratchDir dir;
    ASSERT_FALSE(dir.Path().empty());
    WriteText(dir.Path() + "/a.txt", "hello");
    indexed::WalkScanner scanner;
    indexed::IndexStore store;
    Indexer indexer(scanner, store, nullptr, nullptr);
    indexer.ApplyChangeEvent(FileChangeEvent{FileChangeType::Added, dir.Path() + "/a.txt", ""});
    const uint64_t mtime = Live(store, dir.Path() + "/a.txt")->lastModified;

    std::filesystem::rename(dir.Path() + "/a.txt", dir.Path() + "/b.txt");
    indexer.ApplyChangeEvent(
        FileChangeEvent{FileChangeType::Renamed, dir.Path() + "/b.txt", dir.Path() + "/a.txt"});

    EXPECT_FALSE(Live(store, dir.Path() + "/a.txt").has_value());
    const auto renamed = Live(store, dir.Path() + "/b.txt");
    ASSERT_TRUE(renamed.has_value());
    EXPECT_EQ(renamed->size, 5u);
    EXPECT_EQ(renamed->lastModified, mtime);
    EXPECT_EQ(renamed->name, "b.txt");
}

// B10b: a rename whose old path was never indexed stats the new path.
TEST(Indexer, RenameFromAnUnindexedPathStatsTheNewPath) {
    ScratchDir dir;
    ASSERT_FALSE(dir.Path().empty());
    WriteText(dir.Path() + "/new.txt", "abc");
    indexed::WalkScanner scanner;
    indexed::IndexStore store;
    Indexer indexer(scanner, store, nullptr, nullptr);

    indexer.ApplyChangeEvent(FileChangeEvent{FileChangeType::Renamed, dir.Path() + "/new.txt",
                                             dir.Path() + "/never-indexed.txt"});

    const auto entry = Live(store, dir.Path() + "/new.txt");
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->size, 3u);
}

// B11 (gaps.md #17): a renamed folder takes its whole subtree with it; no
// ghost rows stay under the old name.
TEST(Indexer, RenamedDirectoryMovesItsWholeSubtree) {
    ScratchDir dir;
    ASSERT_FALSE(dir.Path().empty());
    std::filesystem::create_directories(dir.Path() + "/d/sub");
    WriteText(dir.Path() + "/d/f.txt", "1234");
    WriteText(dir.Path() + "/d/sub/g.txt", "12");
    indexed::WalkScanner scanner;
    indexed::IndexStore store;
    Indexer indexer(scanner, store, nullptr, nullptr);
    ASSERT_TRUE(indexer.IndexPaths({dir.Path()}));
    ASSERT_EQ(LiveCountUnder(store, dir.Path() + "/d"), 4u);

    std::filesystem::rename(dir.Path() + "/d", dir.Path() + "/e");
    FileChangeEvent event{FileChangeType::Renamed, dir.Path() + "/e", dir.Path() + "/d"};
    event.coversSubtree = true;
    indexer.ApplyChangeEvent(event);

    EXPECT_EQ(LiveCountUnder(store, dir.Path() + "/d"), 0u);
    EXPECT_EQ(LiveCountUnder(store, dir.Path() + "/e"), 4u);
    const auto moved = Live(store, dir.Path() + "/e/sub/g.txt");
    ASSERT_TRUE(moved.has_value());
    EXPECT_EQ(moved->size, 2u);
}

// B12: a folder moved out of the tree removes everything beneath it.
TEST(Indexer, DirectoryMovedOutRemovesItsSubtree) {
    ScratchDir dir;
    ScratchDir outside;
    ASSERT_FALSE(dir.Path().empty());
    std::filesystem::create_directories(dir.Path() + "/d/sub");
    WriteText(dir.Path() + "/d/sub/g.txt", "12");
    WriteText(dir.Path() + "/keep.txt", "k");
    indexed::WalkScanner scanner;
    indexed::IndexStore store;
    Indexer indexer(scanner, store, nullptr, nullptr);
    ASSERT_TRUE(indexer.IndexPaths({dir.Path()}));

    std::filesystem::rename(dir.Path() + "/d", outside.Path() + "/d");
    FileChangeEvent event{FileChangeType::Removed, dir.Path() + "/d", ""};
    event.coversSubtree = true;
    indexer.ApplyChangeEvent(event);

    EXPECT_EQ(LiveCountUnder(store, dir.Path() + "/d"), 0u);
    EXPECT_TRUE(Live(store, dir.Path() + "/keep.txt").has_value());
}

// B13 (gaps.md #17, review D3): a populated folder moved into the tree gets
// its contents indexed, whichever backend reported it.
TEST(Indexer, DirectoryMovedInIndexesItsContents) {
    ScratchDir dir;
    ASSERT_FALSE(dir.Path().empty());
    std::filesystem::create_directories(dir.Path() + "/d/sub");
    WriteText(dir.Path() + "/d/f.txt", "1234");
    WriteText(dir.Path() + "/d/sub/g.txt", "12");
    indexed::WalkScanner scanner;
    indexed::IndexStore store;
    Indexer indexer(scanner, store, nullptr, nullptr);

    FileChangeEvent event{FileChangeType::Added, dir.Path() + "/d", ""};
    event.coversSubtree = true;
    indexer.ApplyChangeEvent(event);

    EXPECT_EQ(LiveCountUnder(store, dir.Path() + "/d"), 4u);
    const auto deep = Live(store, dir.Path() + "/d/sub/g.txt");
    ASSERT_TRUE(deep.has_value());
    EXPECT_EQ(deep->size, 2u);
}

// T7 (docs/adr/0017): a read-only subvolume (a snapshot) moved in is added
// as a folder but not searched into; a writable one has its contents added.
TEST(Indexer, MovedInSnapshotIsAddedButNotWalked) {
    indexed::testing::BtrfsScratch scratch;
    if (scratch.Path().empty()) {
        GTEST_SKIP() << "the build directory is not on btrfs";
    }
    const std::string sub = scratch.Path() + "/sub";
    const std::string snap = scratch.Path() + "/snap";
    ASSERT_TRUE(scratch.MakeSubvolume(sub));
    ASSERT_TRUE(scratch.MakeSubvolume(snap));
    WriteText(sub + "/f.txt", "1");
    WriteText(snap + "/f.txt", "1");
    ASSERT_TRUE(indexed::testing::SetSubvolumeReadOnly(snap, true));
    indexed::WalkScanner scanner;
    indexed::IndexStore store;
    Indexer indexer(scanner, store, nullptr, nullptr);

    for (const std::string& moved : {sub, snap}) {
        FileChangeEvent event{FileChangeType::Added, moved, ""};
        event.coversSubtree = true;
        indexer.ApplyChangeEvent(event);
    }

    EXPECT_TRUE(Live(store, sub + "/f.txt").has_value());
    EXPECT_TRUE(Live(store, snap).has_value());
    EXPECT_FALSE(Live(store, snap + "/f.txt").has_value());
}

// B14: the walk of a moved-in folder skips excluded folders, as a scan does.
TEST(Indexer, MovedInDirectoryWalkHonoursTheExclusions) {
    ScratchDir dir;
    ASSERT_FALSE(dir.Path().empty());
    std::filesystem::create_directories(dir.Path() + "/d/cache");
    WriteText(dir.Path() + "/d/f.txt", "1");
    WriteText(dir.Path() + "/d/cache/x.bin", "2");
    indexed::WalkScanner scanner;
    indexed::IndexStore store;
    const std::string root = dir.Path();
    Indexer indexer(scanner, store, [root](const std::string&) -> std::unique_ptr<IChangeMonitor> {
        auto monitor = std::make_unique<NiceMock<MockChangeMonitor>>();
        ON_CALL(*monitor, StartMonitoring(_, _))
            .WillByDefault(Invoke([root](const MonitorRequest& request, const std::atomic<bool>&) {
                FileChangeEvent event{FileChangeType::Added, root + "/d", ""};
                event.coversSubtree = true;
                request.onChange(event);
            }));
        return monitor;
    });

    // Not stopped: the walk of a moved-in folder stops with monitoring.
    std::atomic<bool> stopToken{false};
    indexer.StartLiveMonitoring(Options({root}, {root + "/d/cache"}), stopToken);

    EXPECT_TRUE(Live(store, root + "/d/f.txt").has_value());
    EXPECT_FALSE(Live(store, root + "/d/cache").has_value());
    EXPECT_FALSE(Live(store, root + "/d/cache/x.bin").has_value());
}

// R7 (review P3): a root with no monitor, or whose monitor stops on its own
// before monitoring is stopped, is reported as not covered.
TEST(Indexer, RootWithoutAWorkingMonitorIsReportedNotCovered) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    // Whether the last WatchingForChanges status said complete.
    const auto lastCoverage = [&](const indexed::ChangeMonitorFactory& factory,
                                  bool stopped) -> std::optional<bool> {
        std::mutex statusMutex;
        std::optional<bool> complete;
        Indexer indexer(scanner, store, factory, [&](const IndexerStatus& status) {
            if (status.state == IndexerState::WatchingForChanges) {
                std::lock_guard<std::mutex> lock(statusMutex);
                complete = status.liveCoverageComplete;
            }
        });
        std::atomic<bool> stopToken{stopped};
        indexer.StartLiveMonitoring(Options({"/no-such-root/a"}), stopToken);
        std::lock_guard<std::mutex> lock(statusMutex);
        return complete;
    };

    EXPECT_EQ(
        lastCoverage([](const std::string&) -> std::unique_ptr<IChangeMonitor> { return nullptr; },
                     /*stopped=*/true),
        std::optional<bool>(false));

    EXPECT_EQ(lastCoverage(
                  [](const std::string&) -> std::unique_ptr<IChangeMonitor> {
                      auto monitor = std::make_unique<NiceMock<MockChangeMonitor>>();
                      ON_CALL(*monitor, StartMonitoring(_, _))
                          .WillByDefault(
                              Invoke([](const MonitorRequest& request, const std::atomic<bool>&) {
                                  request.onCoverage(MonitorCoverage{true, 4});
                              }));
                      return monitor;
                  },
                  /*stopped=*/false),
              std::optional<bool>(false));
}

namespace {

// A monitor that hands its MonitorRequest to the test, which then delivers
// events through it from the test thread, until monitoring is stopped.
class RelayMonitor : public IChangeMonitor {
public:
    explicit RelayMonitor(std::shared_ptr<std::optional<MonitorRequest>> slot,
                          std::shared_ptr<std::mutex> slotMutex)
        : slot_(std::move(slot)), slotMutex_(std::move(slotMutex)) {}
    bool IsAvailable(const std::string&) const override { return true; }
    void StartMonitoring(const MonitorRequest& request,
                         const std::atomic<bool>& stopToken) override {
        {
            std::lock_guard<std::mutex> lock(*slotMutex_);
            *slot_ = request;
        }
        request.onCoverage(MonitorCoverage{true, 1});
        while (!stopToken.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

private:
    std::shared_ptr<std::optional<MonitorRequest>> slot_;
    std::shared_ptr<std::mutex> slotMutex_;
};

struct Relay {
    std::shared_ptr<std::optional<MonitorRequest>> slot =
        std::make_shared<std::optional<MonitorRequest>>();
    std::shared_ptr<std::mutex> mutex = std::make_shared<std::mutex>();

    indexed::ChangeMonitorFactory Factory() const {
        return [slot = slot, mutex = mutex](const std::string&) -> std::unique_ptr<IChangeMonitor> {
            return std::make_unique<RelayMonitor>(slot, mutex);
        };
    }
    bool WaitReady() const {
        for (int i = 0; i < 2000; ++i) {
            {
                std::lock_guard<std::mutex> lock(*mutex);
                if (slot->has_value()) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }
    void Send(const FileChangeEvent& event) const {
        MonitorRequest request;
        {
            std::lock_guard<std::mutex> lock(*mutex);
            request = **slot;
        }
        request.onChange(event);
    }
};

}  // namespace

// P7a (review P7): while live changes are buffered (a rebuild is running),
// nothing reaches the store; replaying applies them, in order.
TEST(Indexer, BufferedLiveChangesApplyOnlyOnReplayInOrder) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    std::vector<std::string> applied;
    ON_CALL(store, ApplyRemove(_)).WillByDefault(Invoke([&](std::string_view path) {
        applied.push_back(std::string(path));
    }));
    Relay relay;
    Indexer indexer(scanner, store, relay.Factory());
    std::atomic<bool> stop{false};
    std::thread monitoring(
        [&]() { indexer.StartLiveMonitoring(Options({"/no-such-root/a"}), stop); });
    ASSERT_TRUE(relay.WaitReady());

    indexer.BeginBufferingLiveChanges();
    relay.Send(FileChangeEvent{FileChangeType::Removed, "/no-such-root/a/1", ""});
    relay.Send(FileChangeEvent{FileChangeType::Removed, "/no-such-root/a/2", ""});
    EXPECT_TRUE(applied.empty());

    EXPECT_TRUE(indexer.ReplayBufferedLiveChanges(/*rebuildCompleted=*/true));
    EXPECT_THAT(applied, ElementsAre("/no-such-root/a/1", "/no-such-root/a/2"));
    relay.Send(FileChangeEvent{FileChangeType::Removed, "/no-such-root/a/3", ""});
    EXPECT_EQ(applied.size(), 3u);
    EXPECT_FALSE(indexer.ReplayBufferedLiveChanges(/*rebuildCompleted=*/true));

    stop.store(true);
    monitoring.join();
}

// P7b: changes past the buffer's limit are lost, so coverage is reported
// incomplete; a later rebuild that loses none reports it complete again.
TEST(Indexer, BufferOverflowReportsCoverageIncompleteUntilALosslessRound) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    int removes = 0;
    ON_CALL(store, ApplyRemove(_)).WillByDefault(Invoke([&](std::string_view) { ++removes; }));
    std::mutex statusMutex;
    std::optional<bool> lastComplete;
    Relay relay;
    Indexer indexer(scanner, store, relay.Factory(), [&](const IndexerStatus& status) {
        if (status.state == IndexerState::WatchingForChanges) {
            std::lock_guard<std::mutex> lock(statusMutex);
            lastComplete = status.liveCoverageComplete;
        }
    });
    indexer.SetLiveChangeBufferLimit(2);
    std::atomic<bool> stop{false};
    std::thread monitoring(
        [&]() { indexer.StartLiveMonitoring(Options({"/no-such-root/a"}), stop); });
    ASSERT_TRUE(relay.WaitReady());
    const auto complete = [&]() {
        std::lock_guard<std::mutex> lock(statusMutex);
        return lastComplete;
    };

    indexer.BeginBufferingLiveChanges();
    for (int i = 0; i < 3; ++i) {
        relay.Send(
            FileChangeEvent{FileChangeType::Removed, "/no-such-root/a/" + std::to_string(i), ""});
    }
    EXPECT_EQ(complete(), std::optional<bool>(false));
    indexer.ReplayBufferedLiveChanges(/*rebuildCompleted=*/true);
    EXPECT_EQ(removes, 2);
    EXPECT_EQ(complete(), std::optional<bool>(false));
    EXPECT_FALSE(indexer.LiveCoverageComplete());

    // A cancelled rebuild catches nothing up, lossless or not.
    indexer.BeginBufferingLiveChanges();
    relay.Send(FileChangeEvent{FileChangeType::Removed, "/no-such-root/a/y", ""});
    indexer.ReplayBufferedLiveChanges(/*rebuildCompleted=*/false);
    EXPECT_EQ(complete(), std::optional<bool>(false));

    indexer.BeginBufferingLiveChanges();
    relay.Send(FileChangeEvent{FileChangeType::Removed, "/no-such-root/a/x", ""});
    indexer.ReplayBufferedLiveChanges(/*rebuildCompleted=*/true);
    EXPECT_EQ(complete(), std::optional<bool>(true));
    EXPECT_TRUE(indexer.LiveCoverageComplete());

    stop.store(true);
    monitoring.join();
}

// R15 (review): with two roots on one filesystem, fanotify's filesystem-wide
// marks make both monitors report every change; each change is applied once,
// by the monitor whose root it is under.
TEST(Indexer, AChangeReportedByEveryRootsMonitorIsAppliedOnce) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    EXPECT_CALL(store, ApplyRemove(std::string_view("/no-such-root/a/x.txt"))).Times(1);
    Indexer indexer(scanner, store, [](const std::string&) -> std::unique_ptr<IChangeMonitor> {
        auto monitor = std::make_unique<NiceMock<MockChangeMonitor>>();
        ON_CALL(*monitor, StartMonitoring(_, _))
            .WillByDefault(Invoke([](const MonitorRequest& request, const std::atomic<bool>&) {
                request.onChange(
                    FileChangeEvent{FileChangeType::Removed, "/no-such-root/a/x.txt", ""});
            }));
        return monitor;
    });
    std::atomic<bool> stopToken{true};
    indexer.StartLiveMonitoring(Options({"/no-such-root/a", "/no-such-root/b"}), stopToken);
}

// R16 (review): coverage reads incomplete until every monitor has said how
// much it watches; a long initial watch walk is not complete coverage.
TEST(Indexer, CoverageIsIncompleteUntilTheMonitorsReport) {
    NiceMock<MockFileSystemScanner> scanner;
    NiceMock<MockIndexStore> store;
    std::vector<bool> reported;
    Indexer indexer(
        scanner, store,
        [](const std::string&) -> std::unique_ptr<IChangeMonitor> {
            return std::make_unique<NiceMock<MockChangeMonitor>>();
        },
        [&](const IndexerStatus& status) {
            if (status.state == IndexerState::WatchingForChanges) {
                reported.push_back(status.liveCoverageComplete);
            }
        });
    std::atomic<bool> stopToken{true};
    indexer.StartLiveMonitoring(Options({"/no-such-root/a"}), stopToken);
    ASSERT_FALSE(reported.empty());
    EXPECT_EQ(std::count(reported.begin(), reported.end(), true), 0);
}

// Excluded folders can change without the index file following: the app closed
// before the change was applied.
TEST(Indexer, LoadedIndexLeavesOutExcludedFolders) {
    IndexPool pool;
    for (const char* path : {"/s/a.txt", "/s/private", "/s/private/x.txt", "/s/private2"}) {
        FileEntry entry;
        entry.path = path;
        entry.name = entry.path.substr(entry.path.find_last_of('/') + 1);
        pool.AddEntry(entry);
    }
    const std::string idx = ::testing::TempDir() + "indexed_test_indexer_excluded.idx";
    ASSERT_TRUE(IndexSerializer::Save(idx, pool, 1, 0));

    indexed::WalkScanner scanner;
    indexed::IndexStore store;
    Indexer indexer(scanner, store, nullptr, nullptr);
    ScanOptions options;
    options.rootPaths = {"/s"};
    options.excludedPaths = {"/s/private/"};
    ASSERT_TRUE(indexer.StartIndexing(/*force=*/false, options, idx, 2, 3600));

    EXPECT_TRUE(store.GetPool().FindByPath("/s/a.txt").has_value());
    EXPECT_TRUE(store.GetPool().FindByPath("/s/private2").has_value());
    EXPECT_FALSE(store.GetPool().FindByPath("/s/private").has_value());
    EXPECT_FALSE(store.GetPool().FindByPath("/s/private/x.txt").has_value());
    // The file is put right too, and stays as old as it was.
    const IndexSerializer::LoadResult onDisk = IndexSerializer::Load(idx);
    EXPECT_EQ(onDisk.pool.Count(), 2u);
    EXPECT_EQ(onDisk.buildTimestampNs, 1u);
    std::remove(idx.c_str());
}
