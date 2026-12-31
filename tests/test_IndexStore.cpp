#include <gtest/gtest.h>

#include "indexer/IFileSystemScanner.h"
#include "storage/IndexPool.h"
#include "storage/IndexStore.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <thread>
#include <utility>

using indexed::FileEntry;
using indexed::IndexStore;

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

}  // namespace

TEST(IndexStore, BeginWriteAddEntryEndWritePopulatesPool) {
    IndexStore store;

    store.BeginWrite();
    store.AddEntry(MakeEntry("a.txt", "/home/user/a.txt"));
    store.AddEntry(MakeEntry("b.txt", "/home/user/b.txt"));
    store.EndWrite();

    EXPECT_EQ(store.GetPool().Count(), 2u);
    EXPECT_TRUE(store.GetPool().FindByPath("/home/user/a.txt").has_value());
    EXPECT_TRUE(store.GetPool().FindByPath("/home/user/b.txt").has_value());
}

TEST(IndexStore, GetPoolUnchangedUntilEndWriteCalled) {
    IndexStore store;

    store.BeginWrite();
    store.AddEntry(MakeEntry("a.txt", "/home/user/a.txt"));
    store.EndWrite();

    ASSERT_EQ(store.GetPool().Count(), 1u);

    // Start a second generation but do not call EndWrite yet -- readers must
    // still see the first generation's pool.
    store.BeginWrite();
    store.AddEntry(MakeEntry("c.txt", "/home/user/c.txt"));
    store.AddEntry(MakeEntry("d.txt", "/home/user/d.txt"));

    EXPECT_EQ(store.GetPool().Count(), 1u);
    EXPECT_TRUE(store.GetPool().FindByPath("/home/user/a.txt").has_value());
    EXPECT_FALSE(store.GetPool().FindByPath("/home/user/c.txt").has_value());

    store.EndWrite();

    EXPECT_EQ(store.GetPool().Count(), 2u);
    EXPECT_FALSE(store.GetPool().FindByPath("/home/user/a.txt").has_value());
    EXPECT_TRUE(store.GetPool().FindByPath("/home/user/c.txt").has_value());
    EXPECT_TRUE(store.GetPool().FindByPath("/home/user/d.txt").has_value());
}

TEST(IndexStore, ApplyAddMakesEntryFindable) {
    IndexStore store;
    store.BeginWrite();
    store.EndWrite();

    store.ApplyAdd(MakeEntry("new.txt", "/home/user/new.txt"));

    auto found = store.GetPool().FindByPath("/home/user/new.txt");
    ASSERT_TRUE(found.has_value());
    EXPECT_FALSE(store.GetPool().IsDeleted(*found));
}

TEST(IndexStore, ApplyRemoveMarksMatchingEntryDeleted) {
    IndexStore store;
    store.BeginWrite();
    store.AddEntry(MakeEntry("a.txt", "/home/user/a.txt"));
    store.EndWrite();

    store.ApplyRemove("/home/user/a.txt");

    auto found = store.GetPool().FindByPath("/home/user/a.txt");
    // FindByPath skips deleted entries, so it must not find it via that path;
    // inspect via a fresh linear pass instead to confirm it's deleted, not gone.
    EXPECT_FALSE(found.has_value());

    bool sawDeletedEntry = false;
    for (size_t i = 0; i < store.GetPool().Count(); ++i) {
        if (store.GetPool().GetEntry(i).path == "/home/user/a.txt") {
            EXPECT_TRUE(store.GetPool().IsDeleted(i));
            sawDeletedEntry = true;
        }
    }
    EXPECT_TRUE(sawDeletedEntry);
}

TEST(IndexStore, ApplyRemoveOfUnknownPathIsNoop) {
    IndexStore store;
    store.BeginWrite();
    store.EndWrite();

    EXPECT_NO_THROW(store.ApplyRemove("/does/not/exist"));
    EXPECT_EQ(store.GetPool().Count(), 0u);
}

TEST(IndexStore, ApplyRenameMarksOldDeletedAndAddsNew) {
    IndexStore store;
    store.BeginWrite();
    store.AddEntry(MakeEntry("old.txt", "/home/user/old.txt"));
    store.EndWrite();

    store.ApplyRename("/home/user/old.txt", "/home/user/new.txt");

    EXPECT_FALSE(store.GetPool().FindByPath("/home/user/old.txt").has_value());

    auto newEntry = store.GetPool().FindByPath("/home/user/new.txt");
    ASSERT_TRUE(newEntry.has_value());
    EXPECT_FALSE(store.GetPool().IsDeleted(*newEntry));
}

// A rename the store can't carry over (old path not live) changes nothing
// and says so, so the caller stats the new path instead of inventing an
// entry with no size or dates (gaps.md #17).
TEST(IndexStore, ApplyRenameOfUnknownOldPathAddsNothingAndReturnsFalse) {
    IndexStore store;
    store.BeginWrite();
    store.EndWrite();

    EXPECT_FALSE(store.ApplyRename("/home/user/missing.txt", "/home/user/new.txt"));
    EXPECT_FALSE(store.GetPool().FindByPath("/home/user/new.txt").has_value());
}

// gaps.md #17: a rename keeps the entry's size, dates and attributes.
TEST(IndexStore, ApplyRenameKeepsSizeDatesAndAttributes) {
    IndexStore store;
    store.ApplyAdd(MakeEntry("old.txt", "/home/user/old.txt", 4096, 77, 4));

    EXPECT_TRUE(store.ApplyRename("/home/user/old.txt", "/home/user/docs/new.txt"));

    const auto found = store.GetPool().FindByPath("/home/user/docs/new.txt");
    ASSERT_TRUE(found.has_value());
    const auto entry = store.GetPool().GetEntry(*found);
    EXPECT_EQ(entry.name, "new.txt");
    EXPECT_EQ(entry.size, 4096u);
    EXPECT_EQ(entry.lastModified, 77u);
    EXPECT_EQ(entry.attributes, 4u);
}

TEST(IndexStore, RemoveEntriesUnderPathMatchesOnlyTrueDescendants) {
    IndexStore store;
    store.BeginWrite();
    store.AddEntry(MakeEntry("a.txt", "/home/user/a.txt"));
    store.AddEntry(MakeEntry("b.txt", "/home/user/sub/b.txt"));
    store.AddEntry(MakeEntry("c.txt", "/home/user2/c.txt"));
    store.AddEntry(MakeEntry("userx.txt", "/home/userx.txt"));
    store.AddEntry(MakeEntry("user", "/home/user"));  // exact match to the prefix itself
    store.EndWrite();

    store.RemoveEntriesUnderPath("/home/user");

    auto isDeletedByPath = [&](std::string_view path) {
        for (size_t i = 0; i < store.GetPool().Count(); ++i) {
            if (store.GetPool().GetEntry(i).path == path) {
                return store.GetPool().IsDeleted(i);
            }
        }
        ADD_FAILURE() << "path not found: " << path;
        return false;
    };

    EXPECT_TRUE(isDeletedByPath("/home/user/a.txt"));
    EXPECT_TRUE(isDeletedByPath("/home/user/sub/b.txt"));
    EXPECT_FALSE(isDeletedByPath("/home/user2/c.txt"));
    EXPECT_FALSE(isDeletedByPath("/home/userx.txt"));
    EXPECT_TRUE(isDeletedByPath("/home/user"));
}

TEST(IndexStore, LoadPoolInstallsPoolAndBothTimestamps) {
    IndexStore store;
    store.BeginWrite();
    store.AddEntry(MakeEntry("stale.txt", "/home/user/stale.txt"));
    store.EndWrite();
    ASSERT_EQ(store.GetPool().Count(), 1u);

    indexed::IndexPool loaded;
    loaded.AddEntry(MakeEntry("loaded.txt", "/home/user/loaded.txt"));
    loaded.AddEntry(MakeEntry("loaded2.txt", "/home/user/loaded2.txt"));

    constexpr uint64_t kBuildTs = 42ULL;
    constexpr uint64_t kMonitorStopTs = 99ULL;
    store.LoadPool(std::move(loaded), kBuildTs, kMonitorStopTs);

    EXPECT_EQ(store.GetPool().Count(), 2u);
    EXPECT_FALSE(store.GetPool().FindByPath("/home/user/stale.txt").has_value());
    EXPECT_TRUE(store.GetPool().FindByPath("/home/user/loaded.txt").has_value());
    EXPECT_TRUE(store.GetPool().FindByPath("/home/user/loaded2.txt").has_value());
    EXPECT_EQ(store.GetIndexAgeSeconds(kBuildTs), 0u);
    EXPECT_EQ(store.GetLastMonitorStop(), kMonitorStopTs);
}

TEST(IndexStore, GetIndexAgeSecondsReturnsDeltaFromBuildTimestamp) {
    IndexStore store;
    constexpr uint64_t kBuildNs = 1'000'000'000ULL;
    constexpr uint64_t kNowNs = kBuildNs + 100ULL * 1'000'000'000ULL;  // +100 seconds

    store.SetBuildTimestamp(kBuildNs);
    EXPECT_EQ(store.GetIndexAgeSeconds(kNowNs), 100u);
}

TEST(IndexStore, LastMonitorStopRoundTrips) {
    IndexStore store;
    EXPECT_EQ(store.GetLastMonitorStop(), 0u);

    store.SetLastMonitorStop(123456789ULL);
    EXPECT_EQ(store.GetLastMonitorStop(), 123456789ULL);
}

TEST(IndexStore, RepeatedCreateRenameDeleteChurnAccumulatesTombstonesNotLiveGrowth) {
    // Simulates sustained high-churn activity (repeated create/rename/delete
    // of what a user experiences as "one file") without an intervening
    // rebuild: Count() (the pool's total entry count, live + tombstoned)
    // grows until kMinDeletedToReclaim, far above this test, is reached
    // (docs/adr/0020). Live, non-deleted entries must still stay at exactly
    // one throughout.
    IndexStore store;
    store.BeginWrite();
    store.EndWrite();

    constexpr int kCycles = 50;
    std::string currentPath = "/home/user/churn0.txt";
    store.ApplyAdd(MakeEntry("churn0.txt", currentPath));

    for (int i = 1; i <= kCycles; ++i) {
        std::string nextPath = "/home/user/churn" + std::to_string(i) + ".txt";
        store.ApplyRename(currentPath, nextPath);
        currentPath = nextPath;
    }
    store.ApplyRemove(currentPath);

    // Every prior generation (kCycles renames + the final remove) left a
    // tombstone behind; only the very last entry was ever live, and it's
    // deleted now too.
    EXPECT_EQ(store.GetPool().Count(), static_cast<size_t>(kCycles) + 1);

    size_t liveCount = 0;
    for (size_t i = 0; i < store.GetPool().Count(); ++i) {
        if (!store.GetPool().IsDeleted(i)) {
            ++liveCount;
        }
    }
    EXPECT_EQ(liveCount, 0u);
    EXPECT_FALSE(store.GetPool().FindByPath(currentPath).has_value());
}

TEST(IndexStore, RebuildViaBeginWriteEndWriteClearsAccumulatedTombstones) {
    // Proves the rebuild-only compaction policy (ADR 0007) actually works:
    // a fresh BeginWrite/EndWrite generation (what StartIndexing's
    // stale-triggered or forced rescan path does) replaces the whole pool,
    // so tombstones from before the rebuild cannot survive it.
    IndexStore store;
    store.BeginWrite();
    store.EndWrite();

    store.ApplyAdd(MakeEntry("a.txt", "/home/user/a.txt"));
    store.ApplyRename("/home/user/a.txt", "/home/user/b.txt");
    store.ApplyRename("/home/user/b.txt", "/home/user/c.txt");
    store.ApplyRemove("/home/user/c.txt");
    ASSERT_GT(store.GetPool().Count(), 1u);

    store.BeginWrite();
    store.AddEntry(MakeEntry("fresh.txt", "/home/user/fresh.txt"));
    store.EndWrite();

    EXPECT_EQ(store.GetPool().Count(), 1u);
    EXPECT_TRUE(store.GetPool().FindByPath("/home/user/fresh.txt").has_value());
    EXPECT_FALSE(store.GetPool().FindByPath("/home/user/a.txt").has_value());
    EXPECT_FALSE(store.GetPool().FindByPath("/home/user/c.txt").has_value());
}

TEST(IndexStore, SearchMutexSupportsSharedAndExclusiveLocking) {
    IndexStore store;

    {
        std::shared_lock<std::shared_mutex> lock(store.GetSearchMutex());
        EXPECT_TRUE(lock.owns_lock());
    }
    {
        std::unique_lock<std::shared_mutex> lock(store.GetSearchMutex());
        EXPECT_TRUE(lock.owns_lock());
    }
}

// W1 (gaps.md #17): adding a path that is already live replaces it, so a
// watcher reporting the same new file twice can't leave a duplicate row.
TEST(IndexStore, ApplyAddOfALivePathReplacesIt) {
    IndexStore store;
    store.ApplyAdd(MakeEntry("a.txt", "/d/a.txt", 10));
    store.ApplyAdd(MakeEntry("a.txt", "/d/a.txt", 20));

    const indexed::IndexPool& pool = store.GetPool();
    size_t live = 0;
    uint64_t size = 0;
    for (size_t i = 0; i < pool.Count(); ++i) {
        if (!pool.IsDeleted(i)) {
            ++live;
            size = pool.GetEntry(i).size;
        }
    }
    EXPECT_EQ(live, 1u);
    EXPECT_EQ(size, 20u);
}

// R18 (review): staging a rebuild never waits on searches holding the
// search lock (and so never makes them wait).
TEST(IndexStore, StagingARebuildDoesNotTakeTheSearchLock) {
    IndexStore store;
    store.ApplyAdd(MakeEntry("live.txt", "/d/live.txt"));
    std::atomic<bool> staged{false};
    {
        std::shared_lock<std::shared_mutex> searching(store.GetSearchMutex());
        std::thread rebuild([&]() {
            store.BeginWrite();
            store.AddEntry(MakeEntry("new.txt", "/d/new.txt"));
            staged.store(true);
        });
        for (int i = 0; i < 200 && !staged.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        EXPECT_TRUE(staged.load());
        searching.unlock();
        rebuild.join();
    }
    store.EndWrite();
    EXPECT_TRUE(store.GetPool().FindByPath("/d/new.txt").has_value());
    EXPECT_FALSE(store.GetPool().FindByPath("/d/live.txt").has_value());
}

// A program that keeps making and deleting files must not grow the index for
// as long as the app stays open (docs/adr/0020).
TEST(IndexStore, DeletedEntriesAreReclaimedOnceTheyOutnumberTheLiveOnes) {
    IndexStore store;
    store.ApplyAdd(MakeEntry("Keep.txt", "/home/user/Keep.txt", 7, 9, 3));
    size_t largest = 0;
    for (size_t i = 0; i < 3 * IndexStore::kMinDeletedToReclaim; ++i) {
        const std::string path = "/tmp/churn" + std::to_string(i);
        store.ApplyAdd(MakeEntry(path.substr(5), path));
        store.ApplyRemove(path);
        largest = std::max(largest, store.GetPool().Count());
    }
    EXPECT_LE(largest, IndexStore::kMinDeletedToReclaim + 1);

    const std::optional<size_t> kept = store.GetPool().FindByPath("/home/user/Keep.txt");
    ASSERT_TRUE(kept.has_value());
    const auto entry = store.GetPool().GetEntry(*kept);
    EXPECT_EQ(entry.name, "Keep.txt");
    EXPECT_EQ(entry.nameLower, "keep.txt");
    EXPECT_EQ(entry.size, 7u);
    EXPECT_EQ(entry.lastModified, 9u);
    EXPECT_EQ(entry.attributes, 3u);
    EXPECT_EQ(entry.nameTokenSpans.size(), 2u);
    EXPECT_FALSE(store.GetPool().FindByPath("/tmp/churn0").has_value());
}

// Copying a large live index for each small batch of deletions would stall
// searches, so deletions wait until they outnumber what is kept.
TEST(IndexStore, FewDeletionsInALargeIndexAreNotReclaimed) {
    IndexStore store;
    const size_t live = IndexStore::kMinDeletedToReclaim + 10;
    for (size_t i = 0; i < live; ++i) {
        store.ApplyAdd(MakeEntry("k", "/keep/" + std::to_string(i)));
        store.ApplyAdd(MakeEntry("g", "/gone/" + std::to_string(i)));
    }
    store.ApplyAdd(MakeEntry("k", "/keep/last"));
    store.RemoveEntriesUnderPath("/gone");
    EXPECT_EQ(store.GetPool().Count(), 2 * live + 1);

    store.ApplyRemove("/keep/0");
    EXPECT_EQ(store.GetPool().Count(), live);
    EXPECT_EQ(store.GetPool().DeletedCount(), 0u);
}

TEST(IndexStore, RemovingTheRootFolderRemovesEverything) {
    IndexStore store;
    store.ApplyAdd(MakeEntry("a", "/home/a"));
    store.ApplyAdd(MakeEntry("b", "/b"));
    store.RemoveEntriesUnderPath("/");
    EXPECT_EQ(store.GetPool().DeletedCount(), 2u);
}
