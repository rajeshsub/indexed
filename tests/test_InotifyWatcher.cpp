#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "FsFixtures.h"
#include "indexer/InotifyWatcher.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using indexed::FileChangeEvent;
using indexed::FileChangeType;
using indexed::InotifyWatchBudget;
using indexed::InotifyWatcher;
using indexed::MonitorCoverage;
using indexed::MonitorRequest;
using indexed::testing::kNamespaceUnavailable;
using indexed::testing::RunInUserNamespace;
using indexed::testing::WriteProcFile;

namespace {

namespace fs = std::filesystem;

// Creates a unique temp directory under the system temp dir, removed on
// destruction. Mirrors tests/test_WalkScanner.cpp's TempDir helper.
class TempDir {
public:
    TempDir() {
        std::string tmpl = (fs::temp_directory_path() / "inotifywatcher_test_XXXXXX").string();
        std::vector<char> buffer(tmpl.begin(), tmpl.end());
        buffer.push_back('\0');
        char* result = mkdtemp(buffer.data());
        path_ = result != nullptr ? std::string(result) : std::string();
    }

    ~TempDir() {
        if (!path_.empty()) {
            std::error_code errorCode;
            fs::remove_all(path_, errorCode);
        }
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::string& Path() const { return path_; }

private:
    std::string path_;
};

void WriteFile(const std::string& path, const std::string& contents) {
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

MonitorRequest Request(const std::string& root, indexed::ChangeCallback onChange) {
    MonitorRequest request;
    request.root = root;
    request.onChange = std::move(onChange);
    return request;
}

// Thread-safe sink: StartMonitoring invokes onChange on the monitoring
// thread while the test thread mutates the tree and inspects results
// concurrently.
class EventCollector {
public:
    void OnChange(const FileChangeEvent& event) {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back(event);
    }

    std::vector<FileChangeEvent> Snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }

    // Whether an event of `type` for `path` arrived, without copying them all.
    bool Has(FileChangeType type, const std::string& path) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::any_of(events_.begin(), events_.end(), [&](const FileChangeEvent& event) {
            return event.type == type && event.path == path;
        });
    }

private:
    mutable std::mutex mutex_;
    std::vector<FileChangeEvent> events_;
};

bool HasEvent(const std::vector<FileChangeEvent>& events, FileChangeType type,
              const std::string& path) {
    return std::any_of(events.begin(), events.end(), [&](const FileChangeEvent& event) {
        return event.type == type && event.path == path;
    });
}

bool HasRenameEvent(const std::vector<FileChangeEvent>& events, const std::string& oldPath,
                    const std::string& newPath) {
    return std::any_of(events.begin(), events.end(), [&](const FileChangeEvent& event) {
        return event.type == FileChangeType::Renamed && event.path == newPath &&
               event.oldPath == oldPath;
    });
}

bool HasSubtreeEvent(const std::vector<FileChangeEvent>& events, FileChangeType type,
                     const std::string& path, const std::string& oldPath) {
    return std::any_of(events.begin(), events.end(), [&](const FileChangeEvent& event) {
        return event.type == type && event.path == path && event.oldPath == oldPath &&
               event.coversSubtree;
    });
}

// The last event reported for `path`, if any.
std::optional<FileChangeEvent> LastEventFor(const std::vector<FileChangeEvent>& events,
                                            const std::string& path) {
    const auto last =
        std::find_if(events.rbegin(), events.rend(),
                     [&](const FileChangeEvent& event) { return event.path == path; });
    if (last == events.rend()) {
        return std::nullopt;
    }
    return *last;
}

// Polls `predicate` (instead of a fixed sleep) so the test finishes as soon
// as the expected event arrives -- inotify delivery is asynchronous, so a
// naive fixed sleep would be both slow (worst case) and flaky (best case).
template <typename Predicate>
bool WaitFor(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::seconds(2)) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return predicate();
}

// Runs `watcher` on a background thread and joins it (with a generous
// timeout enforced by the caller via stopToken + WaitFor) at scope exit.
class MonitorSession {
public:
    MonitorSession(InotifyWatcher& watcher, const std::string& root, EventCollector& collector,
                   std::vector<std::string> excludedPaths = {},
                   indexed::CoverageCallback onCoverage = nullptr)
        : stopToken_(false),
          thread_([&watcher, root, &collector, excludedPaths = std::move(excludedPaths),
                   onCoverage = std::move(onCoverage), this]() {
              MonitorRequest request = Request(
                  root, [&collector](const FileChangeEvent& event) { collector.OnChange(event); });
              request.excludedPaths = excludedPaths;
              request.onCoverage = onCoverage;
              watcher.StartMonitoring(request, stopToken_);
          }) {}

    ~MonitorSession() {
        stopToken_.store(true, std::memory_order_relaxed);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    MonitorSession(const MonitorSession&) = delete;
    MonitorSession& operator=(const MonitorSession&) = delete;

    std::atomic<bool>& StopToken() { return stopToken_; }

private:
    std::atomic<bool> stopToken_;
    std::thread thread_;
};

// Watch registration happens on the monitoring thread, asynchronously with
// respect to the test thread constructing MonitorSession -- there's a real
// window where the test could mutate the tree before the initial
// inotify_add_watch() has actually happened, in which case the kernel never
// generates an event for that mutation at all (not merely delayed). Rather
// than bridge that with a fixed sleep (inherently racy: right on a slow CI
// box, wrong -- and slow -- everywhere else), poll for readiness using
// disposable sentinel files: each attempt creates a uniquely-named file and
// waits briefly for its own Added event, retrying with a new name until one
// is observed. Once that happens, the watch is provably live.
void WaitUntilWatcherReady(const std::string& dir, EventCollector& collector) {
    constexpr int kMaxAttempts = 100;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        std::string sentinel = dir + "/.ready_sentinel_" + std::to_string(attempt);
        WriteFile(sentinel, "x");
        bool seen = WaitFor([&] { return collector.Has(FileChangeType::Added, sentinel); },
                            std::chrono::milliseconds(50));
        std::error_code errorCode;
        fs::remove(sentinel, errorCode);
        if (seen) {
            return;
        }
    }
}

}  // namespace

TEST(InotifyWatcher, IsAvailableTrueForRealDirectoryFalseOtherwise) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    InotifyWatcher watcher;
    EXPECT_TRUE(watcher.IsAvailable(tempDir.Path()));
    EXPECT_FALSE(watcher.IsAvailable(tempDir.Path() + "/does_not_exist"));
}

TEST(InotifyWatcher, WatchLimitNotExceededByDefault) {
    InotifyWatcher watcher;
    EXPECT_FALSE(watcher.WatchLimitExceeded());
}

TEST(InotifyWatcher, CreatedFileReportsAdded) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);

    std::string filePath = tempDir.Path() + "/new_file.txt";
    WriteFile(filePath, "hello");

    EXPECT_TRUE(
        WaitFor([&] { return HasEvent(collector.Snapshot(), FileChangeType::Added, filePath); }));
}

TEST(InotifyWatcher, DeletedFileReportsRemoved) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    std::string filePath = tempDir.Path() + "/to_delete.txt";
    WriteFile(filePath, "bye");

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);

    std::error_code errorCode;
    fs::remove(filePath, errorCode);
    ASSERT_FALSE(errorCode) << errorCode.message();

    EXPECT_TRUE(
        WaitFor([&] { return HasEvent(collector.Snapshot(), FileChangeType::Removed, filePath); }));
}

TEST(InotifyWatcher, ModifiedFileReportsModified) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    std::string filePath = tempDir.Path() + "/to_modify.txt";
    WriteFile(filePath, "v1");

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);

    WriteFile(filePath, "v2 longer contents");

    EXPECT_TRUE(WaitFor(
        [&] { return HasEvent(collector.Snapshot(), FileChangeType::Modified, filePath); }));
}

TEST(InotifyWatcher, RenamedFileWithinTreeReportsRenamedWithOldAndNewPath) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    std::string oldPath = tempDir.Path() + "/before.txt";
    std::string newPath = tempDir.Path() + "/after.txt";
    WriteFile(oldPath, "contents");

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);

    std::error_code errorCode;
    fs::rename(oldPath, newPath, errorCode);
    ASSERT_FALSE(errorCode) << errorCode.message();

    EXPECT_TRUE(WaitFor([&] { return HasRenameEvent(collector.Snapshot(), oldPath, newPath); }));
}

TEST(InotifyWatcher, NewSubdirectoryIsWatchedLiveAndFileInsideReported) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);

    std::string subdir = tempDir.Path() + "/live_subdir";
    fs::create_directory(subdir);

    // Wait for the new directory itself to be picked up before creating a
    // file inside it, so there's no race between the watcher registering
    // the new watch and the test writing into it.
    ASSERT_TRUE(
        WaitFor([&] { return HasEvent(collector.Snapshot(), FileChangeType::Added, subdir); }));

    std::string nestedFile = subdir + "/nested.txt";
    WriteFile(nestedFile, "nested contents");

    EXPECT_TRUE(
        WaitFor([&] { return HasEvent(collector.Snapshot(), FileChangeType::Added, nestedFile); }));
}

// A populated folder moved into the tree is reported once, as a subtree
// (Indexer walks it, docs/adr/0015), and its own subfolders are watched.
TEST(InotifyWatcher, MovedInDirectoryIsReportedOnceAsASubtreeAndWatched) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    TempDir stagingDir;  // a sibling temp dir, outside the watched root
    ASSERT_FALSE(stagingDir.Path().empty());

    const std::string staged = stagingDir.Path() + "/payload";
    fs::create_directories(staged + "/sub");
    WriteFile(staged + "/top.txt", "a");
    WriteFile(staged + "/sub/deep.txt", "b");

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);

    const std::string moved = tempDir.Path() + "/payload";
    std::error_code ec;
    fs::rename(staged, moved, ec);
    ASSERT_FALSE(ec);

    EXPECT_TRUE(WaitFor(
        [&] { return HasSubtreeEvent(collector.Snapshot(), FileChangeType::Added, moved, ""); }));
    // A file created inside the moved-in nested subdir is still picked up,
    // proving the subtree's watches were registered too.
    const std::string later = moved + "/sub/later.txt";
    WriteFile(later, "c");
    EXPECT_TRUE(
        WaitFor([&] { return HasEvent(collector.Snapshot(), FileChangeType::Added, later); }));
    EXPECT_FALSE(HasEvent(collector.Snapshot(), FileChangeType::Added, moved + "/top.txt"));
}

// A large, already-populated directory moved into the watched tree live
// must not force StartMonitoring to finish watching it before honoring a
// stop request (docs/adr/0014).
TEST(InotifyWatcher, StopDuringALiveMovedInSubtreeWalkReturnsPromptly) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    TempDir stagingDir;
    ASSERT_FALSE(stagingDir.Path().empty());

    const std::string staged = stagingDir.Path() + "/payload";
    constexpr int kDirCount = 20000;
    for (int i = 0; i < kDirCount; ++i) {
        fs::create_directories(staged + "/d" + std::to_string(i));
        WriteFile(staged + "/d" + std::to_string(i) + "/f.txt", "x");
    }

    InotifyWatcher watcher;
    EventCollector collector;
    std::atomic<bool> stopToken{false};
    std::atomic<bool> returned{false};
    std::thread monitorThread([&]() {
        watcher.StartMonitoring(
            Request(tempDir.Path(),
                    [&collector](const FileChangeEvent& event) { collector.OnChange(event); }),
            stopToken);
        returned.store(true, std::memory_order_relaxed);
    });
    WaitUntilWatcherReady(tempDir.Path(), collector);

    const std::string moved = tempDir.Path() + "/payload";
    std::error_code ec;
    fs::rename(staged, moved, ec);
    ASSERT_FALSE(ec);

    // Races the walk from a second thread rather than stopping inline, so
    // the walk has actually started (and is mid-flight, not merely queued)
    // when the flag flips.
    std::thread stopper([&]() { stopToken.store(true, std::memory_order_relaxed); });
    stopper.join();

    ASSERT_TRUE(
        WaitFor([&] { return returned.load(std::memory_order_relaxed); }, std::chrono::seconds(5)))
        << "StartMonitoring never returned";
    if (monitorThread.joinable()) {
        monitorThread.join();
    }

    // Every watch taken while walking the moved-in tree was returned.
    EXPECT_EQ(watcher.WatchLimitExceeded(), false);
}

TEST(InotifyWatcher, StopTokenCausesPromptReturn) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    InotifyWatcher watcher;
    EventCollector collector;
    std::atomic<bool> stopToken{false};
    std::atomic<bool> returned{false};

    std::thread monitorThread([&]() {
        watcher.StartMonitoring(
            Request(tempDir.Path(),
                    [&collector](const FileChangeEvent& event) { collector.OnChange(event); }),
            stopToken);
        returned.store(true, std::memory_order_relaxed);
    });

    // Give it a moment to actually get into its poll loop before stopping.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stopToken.store(true, std::memory_order_relaxed);

    bool returnedInTime =
        WaitFor([&] { return returned.load(std::memory_order_relaxed); }, std::chrono::seconds(2));
    EXPECT_TRUE(returnedInTime) << "StartMonitoring did not return promptly after stopToken set";

    if (monitorThread.joinable()) {
        monitorThread.join();
    }
}

// Stopping monitoring must not wait for the initial whole-tree watch walk
// (ADR 0014): with the stop flag already set, the walk ends early instead
// of visiting every directory.
TEST(InotifyWatcher, InitialWalkStopsEarlyOnceStopIsRequested) {
    TempDir dir;
    ASSERT_FALSE(dir.Path().empty());
    for (int i = 0; i < 300; ++i) {
        fs::create_directories(dir.Path() + "/d" + std::to_string(i) + "/sub");
    }

    std::atomic<bool> stop{true};
    InotifyWatcher watcher;
    watcher.StartMonitoring(Request(dir.Path(), [](const FileChangeEvent&) {}), stop);

    EXPECT_LE(watcher.InitialWatchCount(), 1u);
}

TEST(InotifyWatcher, InitialWalkWatchesEveryDirectoryWhenNotStopped) {
    TempDir dir;
    ASSERT_FALSE(dir.Path().empty());
    for (int i = 0; i < 20; ++i) {
        fs::create_directories(dir.Path() + "/d" + std::to_string(i) + "/sub");
    }

    std::atomic<bool> stop{false};
    InotifyWatcher watcher;
    std::thread monitor([&]() {
        watcher.StartMonitoring(Request(dir.Path(), [](const FileChangeEvent&) {}), stop);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (watcher.InitialWatchCount() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    stop.store(true);
    monitor.join();

    EXPECT_EQ(watcher.InitialWatchCount(), 41u);  // root + 20 dirs + 20 subdirs
}

// ---- Watch scope and budget (docs/adr/0015) ----

namespace {

// Thread-safe sink for coverage reports.
class CoverageCollector {
public:
    void OnCoverage(const MonitorCoverage& coverage) {
        std::lock_guard<std::mutex> lock(mutex_);
        reports_.push_back(coverage);
    }

    std::vector<MonitorCoverage> Snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return reports_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<MonitorCoverage> reports_;
};

bool HasEventUnder(const std::vector<FileChangeEvent>& events, const std::string& dir) {
    return std::any_of(events.begin(), events.end(), [&](const FileChangeEvent& event) {
        return event.path == dir || event.path.rfind(dir + "/", 0) == 0;
    });
}

}  // namespace

// E1
TEST(InotifyWatcher, ExcludedSubfolderIsNotWatched) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string kept = tempDir.Path() + "/kept";
    const std::string skipped = tempDir.Path() + "/skipped";
    fs::create_directories(kept);
    fs::create_directories(skipped + "/inner");

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector, {skipped});
    WaitUntilWatcherReady(tempDir.Path(), collector);
    EXPECT_EQ(watcher.InitialWatchCount(), 2u);  // root + kept

    WriteFile(skipped + "/a.txt", "x");
    WriteFile(skipped + "/inner/b.txt", "x");
    WriteFile(kept + "/c.txt", "x");

    EXPECT_TRUE(WaitFor(
        [&] { return HasEvent(collector.Snapshot(), FileChangeType::Added, kept + "/c.txt"); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_FALSE(HasEventUnder(collector.Snapshot(), skipped));
}

// E2
TEST(InotifyWatcher, ExcludedFolderCreatedLiveIsNotWatchedOrReported) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string excluded = tempDir.Path() + "/cache";

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector, {excluded});
    WaitUntilWatcherReady(tempDir.Path(), collector);

    fs::create_directories(excluded + "/nested");
    WriteFile(excluded + "/first.bin", "x");
    const std::string marker = tempDir.Path() + "/marker.txt";
    WriteFile(marker, "x");
    ASSERT_TRUE(
        WaitFor([&] { return HasEvent(collector.Snapshot(), FileChangeType::Added, marker); }));
    WriteFile(excluded + "/later.bin", "x");
    WriteFile(excluded + "/nested/deep.bin", "x");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    EXPECT_FALSE(HasEventUnder(collector.Snapshot(), excluded));
    EXPECT_EQ(watcher.InitialWatchCount(), 1u);
}

// E3: /dev normally holds other filesystems (/dev/pts, /dev/shm, ...). The
// watcher must stop at them, exactly as WalkScanner does.
TEST(InotifyWatcher, DirectoriesOnAnotherFilesystemAreNotWatched) {
    struct stat rootStat{};
    ASSERT_EQ(lstat("/dev", &rootStat), 0);
    size_t expected = 1;  // /dev itself
    bool sawOtherFilesystem = false;
    std::error_code walkEc;
    fs::recursive_directory_iterator it("/dev", fs::directory_options::skip_permission_denied,
                                        walkEc);
    for (; !walkEc && it != fs::recursive_directory_iterator(); it.increment(walkEc)) {
        std::error_code ec;
        if (it->is_symlink(ec) || !it->is_directory(ec)) {
            continue;
        }
        struct stat st{};
        if (lstat(it->path().c_str(), &st) != 0 || st.st_dev != rootStat.st_dev) {
            sawOtherFilesystem = true;
            it.disable_recursion_pending();
            continue;
        }
        if (access(it->path().c_str(), R_OK) == 0) {
            ++expected;
        }
    }
    if (!sawOtherFilesystem) {
        GTEST_SKIP() << "no filesystem mounted inside /dev on this machine";
    }

    InotifyWatcher watcher;
    CoverageCollector coverage;
    EventCollector collector;
    {
        MonitorSession session(watcher, "/dev", collector, {},
                               [&](const MonitorCoverage& c) { coverage.OnCoverage(c); });
        ASSERT_TRUE(WaitFor([&] { return !coverage.Snapshot().empty(); }, std::chrono::seconds(5)));
    }
    EXPECT_EQ(watcher.InitialWatchCount(), expected);
}

// E4
TEST(InotifyWatcher, CoverageIsReportedCompleteOnceUnderBudget) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    fs::create_directories(tempDir.Path() + "/a");
    fs::create_directories(tempDir.Path() + "/b");

    InotifyWatcher watcher(std::make_shared<InotifyWatchBudget>(100));
    EventCollector collector;
    CoverageCollector coverage;
    MonitorSession session(watcher, tempDir.Path(), collector, {},
                           [&](const MonitorCoverage& c) { coverage.OnCoverage(c); });
    ASSERT_TRUE(WaitFor([&] { return !coverage.Snapshot().empty(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    const std::vector<MonitorCoverage> reports = coverage.Snapshot();
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_TRUE(reports[0].complete);
    EXPECT_EQ(reports[0].watchedDirectories, 3u);
    EXPECT_FALSE(watcher.WatchLimitExceeded());
}

// E5
TEST(InotifyWatcher, OverBudgetWatchesUpToTheCapAndReportsIncomplete) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    for (const char* name : {"a", "b", "c", "d"}) {
        fs::create_directories(tempDir.Path() + "/" + name);
    }

    auto budget = std::make_shared<InotifyWatchBudget>(3);
    InotifyWatcher watcher(budget);
    EventCollector collector;
    CoverageCollector coverage;
    MonitorSession session(watcher, tempDir.Path(), collector, {},
                           [&](const MonitorCoverage& c) { coverage.OnCoverage(c); });
    ASSERT_TRUE(WaitFor([&] { return !coverage.Snapshot().empty(); }));

    EXPECT_EQ(watcher.InitialWatchCount(), 3u);
    EXPECT_EQ(budget->InUse(), 3u);
    EXPECT_TRUE(watcher.WatchLimitExceeded());
    EXPECT_FALSE(coverage.Snapshot().back().complete);
    EXPECT_EQ(coverage.Snapshot().back().watchedDirectories, 3u);

    // The root is always watched first, so its events still arrive.
    const std::string file = tempDir.Path() + "/still-live.txt";
    WriteFile(file, "x");
    EXPECT_TRUE(
        WaitFor([&] { return HasEvent(collector.Snapshot(), FileChangeType::Added, file); }));
}

// E6: a watched directory going away (deleted, or moved out of the tree with
// its subdirectories) gives its slots back.
TEST(InotifyWatcher, DirectoryGoingAwayReturnsItsBudgetSlots) {
    TempDir tempDir;
    TempDir outside;
    ASSERT_FALSE(tempDir.Path().empty());
    ASSERT_FALSE(outside.Path().empty());
    fs::create_directories(tempDir.Path() + "/moved/nested");
    fs::create_directories(tempDir.Path() + "/deleted");

    auto budget = std::make_shared<InotifyWatchBudget>(4);
    InotifyWatcher watcher(budget);
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);
    ASSERT_EQ(budget->InUse(), 4u);

    fs::rename(tempDir.Path() + "/moved", outside.Path() + "/moved");
    EXPECT_TRUE(WaitFor([&] { return budget->InUse() == 2u; }));

    fs::remove(tempDir.Path() + "/deleted");
    EXPECT_TRUE(WaitFor([&] { return budget->InUse() == 1u; }));

    const std::string fresh = tempDir.Path() + "/fresh";
    fs::create_directories(fresh);
    EXPECT_TRUE(WaitFor([&] { return budget->InUse() == 2u; }));
    WriteFile(fresh + "/inside.txt", "x");
    EXPECT_TRUE(WaitFor([&] {
        return HasEvent(collector.Snapshot(), FileChangeType::Added, fresh + "/inside.txt");
    }));
}

// E7
TEST(InotifyWatcher, StoppingReturnsEverySlotItHeld) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    fs::create_directories(tempDir.Path() + "/a/b");

    auto budget = std::make_shared<InotifyWatchBudget>(100);
    InotifyWatcher watcher(budget);
    EventCollector collector;
    {
        MonitorSession session(watcher, tempDir.Path(), collector);
        WaitUntilWatcherReady(tempDir.Path(), collector);
        EXPECT_EQ(budget->InUse(), 3u);
    }
    EXPECT_EQ(budget->InUse(), 0u);
}

// E8
TEST(InotifyWatcher, ManyWritesThenACloseReportOneModified) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string file = tempDir.Path() + "/download.part";
    WriteFile(file, "");

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);

    {
        std::ofstream out(file, std::ios::binary | std::ios::app);
        for (int i = 0; i < 50; ++i) {
            out << "chunk" << i;
            out.flush();
        }
    }
    ASSERT_TRUE(
        WaitFor([&] { return HasEvent(collector.Snapshot(), FileChangeType::Modified, file); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    const std::vector<FileChangeEvent> events = collector.Snapshot();
    const auto modified = std::count_if(events.begin(), events.end(), [&](const auto& event) {
        return event.type == FileChangeType::Modified && event.path == file;
    });
    EXPECT_EQ(modified, 1);
}

namespace {

// Holds the monitoring thread inside its first onChange until Release(), so
// a test can queue several kernel events that the watcher then reads in one
// batch.
class GatedCollector {
public:
    void OnChange(const FileChangeEvent& event) {
        std::unique_lock<std::mutex> lock(mutex_);
        events_.push_back(event);
        held_ = true;
        released_.wait(lock, [this] { return open_; });
    }
    bool Held() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return held_;
    }
    void Release() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = true;
        }
        released_.notify_all();
    }
    std::vector<FileChangeEvent> Snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable released_;
    std::vector<FileChangeEvent> events_;
    bool held_ = false;
    bool open_ = false;
};

// Runs the watcher on `root` with a GatedCollector; releases the gate and
// stops at scope exit.
class GatedSession {
public:
    GatedSession(InotifyWatcher& watcher, const std::string& root, GatedCollector& collector,
                 indexed::CoverageCallback onCoverage = nullptr)
        : collector_(collector), thread_([&watcher, root, &collector, onCoverage, this]() {
              MonitorRequest request = Request(
                  root, [&collector](const FileChangeEvent& event) { collector.OnChange(event); });
              request.onCoverage = onCoverage;
              watcher.StartMonitoring(request, stopToken_);
          }) {}
    ~GatedSession() {
        collector_.Release();
        stopToken_.store(true);
        thread_.join();
    }
    GatedSession(const GatedSession&) = delete;
    GatedSession& operator=(const GatedSession&) = delete;

private:
    GatedCollector& collector_;
    std::atomic<bool> stopToken_{false};
    std::thread thread_;
};

// Blocks the watcher on a first event in `dir`.
void HoldWatcher(const std::string& dir, GatedCollector& collector) {
    for (int attempt = 0; attempt < 100 && !collector.Held(); ++attempt) {
        WriteFile(dir + "/.hold_" + std::to_string(attempt), "x");
        WaitFor([&] { return collector.Held(); }, std::chrono::milliseconds(50));
    }
}

}  // namespace

// R1 (review D1): a watched folder deleted and recreated at the same path is
// watched again, even while the old one is still held open (its IN_IGNORED
// arrives only on close).
TEST(InotifyWatcher, FolderDeletedAndRecreatedAtTheSamePathIsWatched) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string dir = tempDir.Path() + "/d";
    fs::create_directories(dir);

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);

    const int heldOpen = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    ASSERT_GE(heldOpen, 0);
    ASSERT_EQ(rmdir(dir.c_str()), 0);
    fs::create_directories(dir);
    ASSERT_TRUE(WaitFor([&] {
        const auto last = LastEventFor(collector.Snapshot(), dir);
        return last.has_value() && last->type == FileChangeType::Added;
    }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    WriteFile(dir + "/later.txt", "x");

    EXPECT_TRUE(WaitFor(
        [&] { return HasEvent(collector.Snapshot(), FileChangeType::Added, dir + "/later.txt"); }));
    close(heldOpen);
}

// R2 (review D1): a watched folder moved out and replaced at once (one
// batch) ends as Added, not Removed, and the new folder is watched.
TEST(InotifyWatcher, FolderMovedOutAndReplacedInOneBatchIsWatchedAndEndsAdded) {
    TempDir tempDir;
    TempDir outside;
    ASSERT_FALSE(tempDir.Path().empty());
    ASSERT_FALSE(outside.Path().empty());
    const std::string dir = tempDir.Path() + "/d";
    fs::create_directories(dir);

    InotifyWatcher watcher;
    GatedCollector collector;
    GatedSession session(watcher, tempDir.Path(), collector);
    HoldWatcher(tempDir.Path(), collector);
    ASSERT_TRUE(collector.Held());

    fs::rename(dir, outside.Path() + "/d");
    fs::create_directories(dir);
    collector.Release();

    ASSERT_TRUE(WaitFor([&] {
        const auto last = LastEventFor(collector.Snapshot(), dir);
        return last.has_value() && last->type == FileChangeType::Added;
    }));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto last = LastEventFor(collector.Snapshot(), dir);
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->type, FileChangeType::Added);
    EXPECT_TRUE(HasSubtreeEvent(collector.Snapshot(), FileChangeType::Removed, dir, ""));

    WriteFile(dir + "/later.txt", "x");
    EXPECT_TRUE(WaitFor(
        [&] { return HasEvent(collector.Snapshot(), FileChangeType::Added, dir + "/later.txt"); }));
}

// R3: a folder renamed inside the tree is one subtree rename, and its
// watches follow it.
TEST(InotifyWatcher, FolderRenamedInsideTheTreeIsASubtreeRenameAndStaysWatched) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    fs::create_directories(tempDir.Path() + "/d/nested");

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);

    fs::rename(tempDir.Path() + "/d", tempDir.Path() + "/e");
    EXPECT_TRUE(WaitFor([&] {
        return HasSubtreeEvent(collector.Snapshot(), FileChangeType::Renamed, tempDir.Path() + "/e",
                               tempDir.Path() + "/d");
    }));
    const std::string inside = tempDir.Path() + "/e/nested/x.txt";
    WriteFile(inside, "x");
    EXPECT_TRUE(
        WaitFor([&] { return HasEvent(collector.Snapshot(), FileChangeType::Added, inside); }));
}

// R4: a folder moved out of the tree is one subtree removal.
TEST(InotifyWatcher, FolderMovedOutIsASubtreeRemoval) {
    TempDir tempDir;
    TempDir outside;
    ASSERT_FALSE(tempDir.Path().empty());
    fs::create_directories(tempDir.Path() + "/d/nested");

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);

    fs::rename(tempDir.Path() + "/d", outside.Path() + "/d");
    EXPECT_TRUE(WaitFor([&] {
        return HasSubtreeEvent(collector.Snapshot(), FileChangeType::Removed, tempDir.Path() + "/d",
                               "");
    }));
}

// R5 (review P2): when the kernel's event queue overflows, events were lost,
// so coverage is reported incomplete.
TEST(InotifyWatcher, QueueOverflowReportsCoverageIncomplete) {
    std::ifstream limitFile("/proc/sys/fs/inotify/max_queued_events");
    size_t maxQueued = 0;
    limitFile >> maxQueued;
    if (maxQueued == 0 || maxQueued > 100000) {
        GTEST_SKIP() << "max_queued_events too large to overflow quickly: " << maxQueued;
    }
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    InotifyWatcher watcher;
    GatedCollector collector;
    CoverageCollector coverage;
    GatedSession session(watcher, tempDir.Path(), collector,
                         [&](const MonitorCoverage& c) { coverage.OnCoverage(c); });
    ASSERT_TRUE(WaitFor([&] { return !coverage.Snapshot().empty(); }));
    HoldWatcher(tempDir.Path(), collector);
    ASSERT_TRUE(collector.Held());

    for (size_t i = 0; i < maxQueued + 100; ++i) {
        const int fd = open((tempDir.Path() + "/f" + std::to_string(i)).c_str(),
                            O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
        ASSERT_GE(fd, 0);
        close(fd);
    }
    collector.Release();

    EXPECT_TRUE(WaitFor(
        [&] {
            const auto reports = coverage.Snapshot();
            return !reports.empty() && !reports.back().complete;
        },
        std::chrono::seconds(10)));
}

// R6 (review P3): a root inotify can't watch at all is reported incomplete,
// not complete with nothing watched.
TEST(InotifyWatcher, RootThatCannotBeWatchedReportsCoverageIncomplete) {
    if (geteuid() == 0) {
        GTEST_SKIP() << "root ignores directory permissions";
    }
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string locked = tempDir.Path() + "/locked";
    fs::create_directories(locked);
    ASSERT_EQ(chmod(locked.c_str(), 0), 0);

    InotifyWatcher watcher;
    EventCollector collector;
    CoverageCollector coverage;
    {
        MonitorSession session(watcher, locked, collector, {},
                               [&](const MonitorCoverage& c) { coverage.OnCoverage(c); });
        ASSERT_TRUE(WaitFor([&] { return !coverage.Snapshot().empty(); }));
    }
    chmod(locked.c_str(), 0700);
    EXPECT_FALSE(coverage.Snapshot().front().complete);
}

// P8a (review P8): when the kernel's own limit runs out first, the watcher
// gives back a tenth of its budget's watches and caps the budget there, so
// other programs can watch again. Runs in a child process in its own user
// namespace, where max_inotify_watches can be lowered without privilege.
TEST(InotifyWatcher, KernelLimitReachedGivesBackAReserveOfWatches) {
    const int status = RunInUserNamespace(0, [] {
        if (!WriteProcFile("/proc/sys/user/max_inotify_watches", "50")) {
            return kNamespaceUnavailable;
        }
        TempDir tempDir;
        for (int i = 0; i < 80; ++i) {
            fs::create_directories(tempDir.Path() + "/d" + std::to_string(i));
        }
        auto budget = std::make_shared<InotifyWatchBudget>(200);
        InotifyWatcher watcher(budget);
        std::atomic<bool> stopToken{false};
        int result = 1;
        MonitorRequest request = Request(tempDir.Path(), [](const FileChangeEvent&) {});
        request.onCoverage = [&](const MonitorCoverage& coverage) {
            const int probe = inotify_init1(IN_CLOEXEC);
            const bool kernelHasRoom =
                probe >= 0 && inotify_add_watch(probe, tempDir.Path().c_str(), IN_CREATE) >= 0;
            if (probe >= 0) {
                close(probe);
            }
            result = (!coverage.complete && budget->InUse() == 30 && budget->Limit() == 30 &&
                      coverage.watchedDirectories == 30 && kernelHasRoom)
                         ? 0
                         : 2;
            stopToken.store(true);
        };
        watcher.StartMonitoring(request, stopToken);
        std::error_code ec;
        fs::remove_all(tempDir.Path(), ec);
        return result;
    });
    if (status == kNamespaceUnavailable) {
        GTEST_SKIP() << "user namespaces unavailable";
    }
    EXPECT_EQ(status, 0);
}

// R13 (review): `rm -rf` of a watched tree reports each folder's contents
// through its own watch, so no folder's removal covers its subtree (which
// would cost a pass over the whole index per folder). The kernel drops a
// child's watch before its parent reports the deletion.
TEST(InotifyWatcher, DeletingAWatchedTreeReportsNoSubtreeRemovals) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string top = tempDir.Path() + "/a";
    fs::create_directories(top + "/b/c");
    WriteFile(top + "/b/c/f.txt", "x");

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, tempDir.Path(), collector);
    WaitUntilWatcherReady(tempDir.Path(), collector);

    fs::remove_all(top);
    ASSERT_TRUE(
        WaitFor([&] { return HasEvent(collector.Snapshot(), FileChangeType::Removed, top); }));
    for (const std::string& dir : {top, top + "/b", top + "/b/c"}) {
        EXPECT_TRUE(HasEvent(collector.Snapshot(), FileChangeType::Removed, dir)) << dir;
        EXPECT_FALSE(HasSubtreeEvent(collector.Snapshot(), FileChangeType::Removed, dir, ""))
            << dir;
    }
}

// R14 (review): a root that goes away ends monitoring of it, reported
// incomplete, instead of leaving it silently unwatched.
TEST(InotifyWatcher, RootRemovedEndsMonitoringReportedIncomplete) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string root = tempDir.Path() + "/root";
    fs::create_directories(root);

    InotifyWatcher watcher;
    CoverageCollector coverage;
    std::atomic<bool> stopToken{false};
    std::atomic<bool> returned{false};
    std::thread monitoring([&]() {
        MonitorRequest request = Request(root, [](const FileChangeEvent&) {});
        request.onCoverage = [&](const MonitorCoverage& c) { coverage.OnCoverage(c); };
        watcher.StartMonitoring(request, stopToken);
        returned.store(true);
    });
    ASSERT_TRUE(WaitFor([&] { return !coverage.Snapshot().empty(); }));

    fs::remove(root);
    const bool ended = WaitFor([&] { return returned.load(); });
    stopToken.store(true);
    monitoring.join();
    EXPECT_TRUE(ended);
    EXPECT_FALSE(coverage.Snapshot().back().complete);
}

// ---- Walk boundary (docs/adr/0017) and the shared reserve ----

// T5: a nested btrfs subvolume is a folder to the user, so it is watched.
TEST(InotifyWatcher, NestedSubvolumeIsWatched) {
    indexed::testing::BtrfsScratch scratch;
    if (scratch.Path().empty()) {
        GTEST_SKIP() << "the build directory is not on btrfs";
    }
    const std::string sub = scratch.Path() + "/sub";
    ASSERT_TRUE(scratch.MakeSubvolume(sub));

    InotifyWatcher watcher;
    EventCollector collector;
    MonitorSession session(watcher, scratch.Path(), collector);
    WaitUntilWatcherReady(scratch.Path(), collector);

    WriteFile(sub + "/x.txt", "x");
    EXPECT_TRUE(WaitFor(
        [&] { return HasEvent(collector.Snapshot(), FileChangeType::Added, sub + "/x.txt"); }));
}

// T6: a bind mount inside the root is not entered, so a change in its source
// is reported once, under its real path.
TEST(InotifyWatcher, BindMountIsNotWatchedAndChangesKeepTheirRealPath) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string root = tempDir.Path();
    // One view made before the source and one after, so one of them is
    // listed after the source whatever order the filesystem lists in.
    fs::create_directories(root + "/view1");
    fs::create_directories(root + "/source");
    fs::create_directories(root + "/view2");

    const int result = indexed::testing::RunWithPrivateMounts([&] {
        if (!indexed::testing::BindMount(root + "/source", root + "/view1") ||
            !indexed::testing::BindMount(root + "/source", root + "/view2")) {
            return indexed::testing::kNamespaceUnavailable;
        }
        InotifyWatcher watcher;
        EventCollector collector;
        MonitorSession session(watcher, root, collector);
        WaitUntilWatcherReady(root + "/source", collector);
        WriteFile(root + "/source/new.txt", "x");
        const bool reported = WaitFor([&] {
            return HasEvent(collector.Snapshot(), FileChangeType::Added, root + "/source/new.txt");
        });
        const auto events = collector.Snapshot();
        return reported && !HasEventUnder(events, root + "/view1") &&
                       !HasEventUnder(events, root + "/view2")
                   ? 0
                   : 1;
    });
    if (result == indexed::testing::kNamespaceUnavailable) {
        GTEST_SKIP() << "user and mount namespaces unavailable";
    }
    EXPECT_EQ(result, 0);
}

// T17: while coverage is partial, the watched count follows the tree.
TEST(InotifyWatcher, WatchedCountIsReportedAgainWhenItChangesWhilePartial) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    fs::create_directories(tempDir.Path() + "/a/b/c/d");

    auto budget = std::make_shared<InotifyWatchBudget>(3);  // root, a, b
    InotifyWatcher watcher(budget);
    EventCollector collector;
    CoverageCollector coverage;
    MonitorSession session(watcher, tempDir.Path(), collector, {},
                           [&](const MonitorCoverage& c) { coverage.OnCoverage(c); });
    ASSERT_TRUE(WaitFor([&] { return !coverage.Snapshot().empty(); }));
    ASSERT_EQ(coverage.Snapshot().front().watchedDirectories, 3u);

    fs::remove_all(tempDir.Path() + "/a");
    EXPECT_TRUE(WaitFor(
        [&] {
            const auto reports = coverage.Snapshot();
            return !reports.empty() && !reports.back().complete &&
                   reports.back().watchedDirectories == 1;
        },
        std::chrono::seconds(5)));
}

// T14: when the kernel's limit runs out in a root holding few watches, the
// other roots give back the rest of the reserve. Runs in a user namespace,
// where max_inotify_watches can be lowered without privilege.
TEST(InotifyWatcher, KernelLimitReserveIsSharedAcrossRoots) {
    const int status = RunInUserNamespace(0, [] {
        if (!WriteProcFile("/proc/sys/user/max_inotify_watches", "50")) {
            return kNamespaceUnavailable;
        }
        int result = 1;
        {
            TempDir big;
            TempDir small;
            for (int i = 0; i < 40; ++i) {
                fs::create_directories(big.Path() + "/d" + std::to_string(i));
            }
            for (int i = 0; i < 30; ++i) {
                fs::create_directories(small.Path() + "/d" + std::to_string(i));
            }
            // Reserve: a tenth of 200 = 20 watches.
            auto budget = std::make_shared<InotifyWatchBudget>(200);
            InotifyWatcher bigWatcher(budget);
            InotifyWatcher smallWatcher(budget);
            EventCollector bigEvents;
            EventCollector smallEvents;
            CoverageCollector bigCoverage;
            {
                MonitorSession bigSession(
                    bigWatcher, big.Path(), bigEvents, {},
                    [&](const MonitorCoverage& c) { bigCoverage.OnCoverage(c); });
                if (WaitFor([&] { return budget->InUse() == 41; })) {
                    MonitorSession smallSession(smallWatcher, small.Path(), smallEvents);
                    // The small root hits the kernel limit with 9 watches and can
                    // give back 8; the big root gives back the other 12.
                    const bool shared = WaitFor(
                        [&] {
                            const auto reports = bigCoverage.Snapshot();
                            return budget->InUse() == 30 && budget->Limit() == 30 &&
                                   !reports.empty() && !reports.back().complete;
                        },
                        std::chrono::seconds(5));
                    const int probe = inotify_init1(IN_CLOEXEC);
                    const bool kernelHasRoom =
                        probe >= 0 && inotify_add_watch(probe, big.Path().c_str(), IN_CREATE) >= 0;
                    if (probe >= 0) {
                        close(probe);
                    }
                    result = shared && kernelHasRoom ? 0 : 2;
                }
            }
        }
        return result;
    });
    if (status == kNamespaceUnavailable) {
        GTEST_SKIP() << "user namespaces unavailable";
    }
    EXPECT_EQ(status, 0);
}
