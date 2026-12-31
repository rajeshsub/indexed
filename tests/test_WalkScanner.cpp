#include <gtest/gtest.h>

#include "FsFixtures.h"
#include "indexer/WalkScanner.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using indexed::FileEntry;
using indexed::kAttrDirectory;
using indexed::kAttrHidden;
using indexed::ScanOptions;
using indexed::WalkScanner;

namespace {

namespace fs = std::filesystem;

// Thread-safe sink: WalkScanner may invoke onEntry/onProgress concurrently
// from multiple worker threads, so the test fixture must synchronize.
class CollectingSink {
public:
    void OnEntry(const FileEntry& entry) {
        std::lock_guard<std::mutex> lock(mutex_);
        entriesByPath_[entry.path] = entry;
    }

    void OnProgress(uint64_t filesFound, const std::string& currentDir) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++progressCalls_;
        lastFilesFound_ = filesFound;
        (void)currentDir;
    }

    bool Contains(const std::string& path) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entriesByPath_.find(path) != entriesByPath_.end();
    }

    std::optional<FileEntry> Find(const std::string& path) const {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entriesByPath_.find(path);
        if (it == entriesByPath_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    size_t Count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entriesByPath_.size();
    }

    bool AnyPathStartsWith(const std::string& prefix) const {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [path, entry] : entriesByPath_) {
            if (path.compare(0, prefix.size(), prefix) == 0) {
                return true;
            }
        }
        return false;
    }

    int ProgressCalls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return progressCalls_;
    }

private:
    mutable std::mutex mutex_;
    std::unordered_map<std::string, FileEntry> entriesByPath_;
    int progressCalls_ = 0;
    uint64_t lastFilesFound_ = 0;
};

// Creates a unique temp directory under the system temp dir, removed on
// destruction. Using mkdtemp keeps this independent of any fixture beyond
// plain POSIX.
class TempDir {
public:
    TempDir() {
        std::string tmpl = (fs::temp_directory_path() / "walkscanner_test_XXXXXX").string();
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

}  // namespace

TEST(WalkScanner, FastScanAvailableIsAlwaysFalse) {
    WalkScanner scanner;
    EXPECT_FALSE(scanner.FastScanAvailable("/"));
    EXPECT_FALSE(scanner.FastScanAvailable("/nonexistent"));
}

TEST(WalkScanner, WalksMultiFileMultiDirTree) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    fs::create_directories(tempDir.Path() + "/subdir");
    fs::create_directories(tempDir.Path() + "/.hidden_dir");
    WriteFile(tempDir.Path() + "/top.txt", "top-level file");
    WriteFile(tempDir.Path() + "/subdir/nested.txt", "nested file contents");
    WriteFile(tempDir.Path() + "/.hidden_file", "dotfile");

    CollectingSink sink;
    ScanOptions options;
    options.rootPaths = {tempDir.Path()};
    std::atomic<bool> cancelToken{false};

    WalkScanner scanner;
    scanner.Scan(
        options, [&](const FileEntry& entry) { sink.OnEntry(entry); },
        [&](uint64_t filesFound, const std::string& currentDir) {
            sink.OnProgress(filesFound, currentDir);
        },
        cancelToken);

    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/top.txt"));
    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/subdir"));
    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/subdir/nested.txt"));
    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/.hidden_file"));
    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/.hidden_dir"));
    EXPECT_EQ(sink.Count(), 5u);

    auto topEntry = sink.Find(tempDir.Path() + "/top.txt");
    ASSERT_TRUE(topEntry.has_value());
    EXPECT_EQ(topEntry->name, "top.txt");
    EXPECT_EQ(topEntry->size, std::string("top-level file").size());
    EXPECT_GT(topEntry->lastModified, 0u);
    EXPECT_EQ(topEntry->attributes & kAttrDirectory, 0u);
    EXPECT_EQ(topEntry->attributes & kAttrHidden, 0u);

    auto subdirEntry = sink.Find(tempDir.Path() + "/subdir");
    ASSERT_TRUE(subdirEntry.has_value());
    EXPECT_NE(subdirEntry->attributes & kAttrDirectory, 0u);

    auto hiddenFileEntry = sink.Find(tempDir.Path() + "/.hidden_file");
    ASSERT_TRUE(hiddenFileEntry.has_value());
    EXPECT_NE(hiddenFileEntry->attributes & kAttrHidden, 0u);

    auto hiddenDirEntry = sink.Find(tempDir.Path() + "/.hidden_dir");
    ASSERT_TRUE(hiddenDirEntry.has_value());
    EXPECT_NE(hiddenDirEntry->attributes & kAttrDirectory, 0u);
    EXPECT_NE(hiddenDirEntry->attributes & kAttrHidden, 0u);

    EXPECT_GT(sink.ProgressCalls(), 0);
}

TEST(WalkScanner, ExcludedSubdirectoryIsPruned) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    fs::create_directories(tempDir.Path() + "/keep");
    fs::create_directories(tempDir.Path() + "/excluded/nested");
    WriteFile(tempDir.Path() + "/keep/a.txt", "a");
    WriteFile(tempDir.Path() + "/excluded/b.txt", "b");
    WriteFile(tempDir.Path() + "/excluded/nested/c.txt", "c");

    CollectingSink sink;
    ScanOptions options;
    options.rootPaths = {tempDir.Path()};
    options.excludedPaths = {tempDir.Path() + "/excluded/"};  // trailing slash on purpose
    std::atomic<bool> cancelToken{false};

    WalkScanner scanner;
    scanner.Scan(
        options, [&](const FileEntry& entry) { sink.OnEntry(entry); },
        [&](uint64_t, const std::string&) {}, cancelToken);

    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/keep"));
    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/keep/a.txt"));
    EXPECT_FALSE(sink.Contains(tempDir.Path() + "/excluded"));
    EXPECT_FALSE(sink.Contains(tempDir.Path() + "/excluded/b.txt"));
    EXPECT_FALSE(sink.Contains(tempDir.Path() + "/excluded/nested"));
    EXPECT_FALSE(sink.Contains(tempDir.Path() + "/excluded/nested/c.txt"));
    EXPECT_FALSE(sink.AnyPathStartsWith(tempDir.Path() + "/excluded"));
}

TEST(WalkScanner, SymlinkIsSkippedEntirely) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    fs::create_directories(tempDir.Path() + "/realdir");
    WriteFile(tempDir.Path() + "/realdir/real.txt", "real file");
    WriteFile(tempDir.Path() + "/target.txt", "symlink target contents");

    std::error_code errorCode;
    fs::create_symlink(tempDir.Path() + "/target.txt", tempDir.Path() + "/link_to_file.txt",
                       errorCode);
    ASSERT_FALSE(errorCode) << errorCode.message();
    fs::create_directory_symlink(tempDir.Path() + "/realdir", tempDir.Path() + "/link_to_dir",
                                 errorCode);
    ASSERT_FALSE(errorCode) << errorCode.message();

    CollectingSink sink;
    ScanOptions options;
    options.rootPaths = {tempDir.Path()};
    std::atomic<bool> cancelToken{false};

    WalkScanner scanner;
    scanner.Scan(
        options, [&](const FileEntry& entry) { sink.OnEntry(entry); },
        [&](uint64_t, const std::string&) {}, cancelToken);

    // Real content is still found.
    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/target.txt"));
    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/realdir/real.txt"));

    // Symlinks themselves are never emitted...
    EXPECT_FALSE(sink.Contains(tempDir.Path() + "/link_to_file.txt"));
    EXPECT_FALSE(sink.Contains(tempDir.Path() + "/link_to_dir"));
    // ...and a symlinked directory is never descended into (which would
    // otherwise re-surface real.txt under a second path).
    EXPECT_FALSE(sink.Contains(tempDir.Path() + "/link_to_dir/real.txt"));
}

TEST(WalkScanner, NestedRedundantRootsDoNotDoubleEmit) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    fs::create_directories(tempDir.Path() + "/child/grand");
    WriteFile(tempDir.Path() + "/child/a.txt", "a");
    WriteFile(tempDir.Path() + "/child/grand/b.txt", "b");

    CollectingSink sink;
    std::atomic<int> emitCount{0};
    ScanOptions options;
    // Parent and a nested child both listed -- the child is redundant.
    options.rootPaths = {tempDir.Path(), tempDir.Path() + "/child"};
    std::atomic<bool> cancelToken{false};

    WalkScanner scanner;
    scanner.Scan(
        options,
        [&](const FileEntry& entry) {
            sink.OnEntry(entry);
            emitCount.fetch_add(1, std::memory_order_relaxed);
        },
        [&](uint64_t, const std::string&) {}, cancelToken);

    // child, child/a.txt, child/grand, child/grand/b.txt = 4 distinct entries,
    // each emitted exactly once (no duplicate from the redundant "/child" root).
    EXPECT_EQ(sink.Count(), 4u);
    EXPECT_EQ(emitCount.load(), 4);
    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/child/a.txt"));
    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/child/grand/b.txt"));
}

TEST(WalkScanner, CancellationStopsEarly) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    constexpr int kDirCount = 300;
    for (int i = 0; i < kDirCount; ++i) {
        std::string dirPath = tempDir.Path() + "/dir" + std::to_string(i);
        fs::create_directories(dirPath);
        WriteFile(dirPath + "/file.txt", "contents");
    }

    CollectingSink sink;
    std::atomic<bool> cancelToken{false};
    std::atomic<int> entriesSeen{0};

    ScanOptions options;
    options.rootPaths = {tempDir.Path()};

    WalkScanner scanner;
    scanner.Scan(
        options,
        [&](const FileEntry& entry) {
            sink.OnEntry(entry);
            if (entriesSeen.fetch_add(1, std::memory_order_relaxed) + 1 >= 10) {
                cancelToken.store(true, std::memory_order_relaxed);
            }
        },
        [&](uint64_t, const std::string&) {}, cancelToken);

    // 300 dirs * 2 entries each (dir + file) = 600 possible entries; cancelling
    // after ~10 must leave the walk well short of the full set.
    EXPECT_LT(sink.Count(), 600u);
    EXPECT_GT(sink.Count(), 0u);
}

TEST(WalkScanner, ProgressCallbackFires) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    fs::create_directories(tempDir.Path() + "/a");
    fs::create_directories(tempDir.Path() + "/b");
    WriteFile(tempDir.Path() + "/a/1.txt", "1");
    WriteFile(tempDir.Path() + "/b/2.txt", "22");

    CollectingSink sink;
    ScanOptions options;
    options.rootPaths = {tempDir.Path()};
    std::atomic<bool> cancelToken{false};

    WalkScanner scanner;
    scanner.Scan(
        options, [&](const FileEntry& entry) { sink.OnEntry(entry); },
        [&](uint64_t filesFound, const std::string& currentDir) {
            sink.OnProgress(filesFound, currentDir);
        },
        cancelToken);

    EXPECT_GT(sink.ProgressCalls(), 0);
}

TEST(WalkScanner, SingleRegularFileRootEmitsThatFileOnly) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    const std::string filePath = tempDir.Path() + "/lonely.txt";
    WriteFile(filePath, "twelve bytes");  // 12 bytes

    CollectingSink sink;
    ScanOptions options;
    options.rootPaths = {filePath};
    std::atomic<bool> cancelToken{false};

    WalkScanner scanner;
    scanner.Scan(
        options, [&](const FileEntry& entry) { sink.OnEntry(entry); },
        [&](uint64_t filesFound, const std::string& currentDir) {
            sink.OnProgress(filesFound, currentDir);
        },
        cancelToken);

    EXPECT_EQ(sink.Count(), 1u);
    auto entry = sink.Find(filePath);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->name, "lonely.txt");
    EXPECT_EQ(entry->path, filePath);
    EXPECT_EQ(entry->size, std::string("twelve bytes").size());
    EXPECT_GT(entry->lastModified, 0u);
    EXPECT_EQ(entry->attributes & kAttrDirectory, 0u);
    EXPECT_EQ(entry->attributes & kAttrHidden, 0u);
}

TEST(WalkScanner, NonexistentFileRootEmitsNothing) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    CollectingSink sink;
    ScanOptions options;
    options.rootPaths = {tempDir.Path() + "/does_not_exist.txt"};
    std::atomic<bool> cancelToken{false};

    WalkScanner scanner;
    scanner.Scan(
        options, [&](const FileEntry& entry) { sink.OnEntry(entry); },
        [&](uint64_t filesFound, const std::string& currentDir) {
            sink.OnProgress(filesFound, currentDir);
        },
        cancelToken);

    EXPECT_EQ(sink.Count(), 0u);
}

TEST(WalkScanner, MixedFileAndDirectoryRootsBothContribute) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());

    fs::create_directories(tempDir.Path() + "/tree");
    WriteFile(tempDir.Path() + "/tree/inside.txt", "a");
    const std::string looseFile = tempDir.Path() + "/loose.txt";
    WriteFile(looseFile, "bb");

    CollectingSink sink;
    ScanOptions options;
    options.rootPaths = {tempDir.Path() + "/tree", looseFile};
    std::atomic<bool> cancelToken{false};

    WalkScanner scanner;
    scanner.Scan(
        options, [&](const FileEntry& entry) { sink.OnEntry(entry); },
        [&](uint64_t filesFound, const std::string& currentDir) {
            sink.OnProgress(filesFound, currentDir);
        },
        cancelToken);

    EXPECT_TRUE(sink.Contains(tempDir.Path() + "/tree/inside.txt"));
    EXPECT_TRUE(sink.Contains(looseFile));
    auto looseEntry = sink.Find(looseFile);
    ASSERT_TRUE(looseEntry.has_value());
    EXPECT_EQ(looseEntry->name, "loose.txt");
}

// Mount-boundary crossing (st_dev differs from the root's own st_dev) is not
// covered by an automated test here: reliably fabricating a second mount
// point requires root privileges (a loopback/bind mount) which is not
// available in this test environment. The behavior is implemented per
// indexed-plan.md §7.1 (compare st_dev against the root's captured st_dev,
// descend anyway when the child directory is itself a selected root) but is
// a documented coverage gap rather than faked with a fake filesystem.

// C1 (gaps.md #13): a live Added event for a directory must index the
// directory itself; Scan() would walk its contents instead.
TEST(WalkScanner, StatPathOnADirectoryReturnsTheDirectoryItself) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string dir = tempDir.Path() + "/.newfolder";
    fs::create_directories(dir + "/child");
    WriteFile(dir + "/child/file.txt", "x");

    WalkScanner scanner;
    const std::optional<FileEntry> entry = scanner.StatPath(dir);

    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->path, dir);
    EXPECT_EQ(entry->name, ".newfolder");
    EXPECT_NE(entry->attributes & kAttrDirectory, 0u);
    EXPECT_NE(entry->attributes & kAttrHidden, 0u);
    EXPECT_GT(entry->lastModified, 0u);
}

// C2
TEST(WalkScanner, StatPathOnAFileReturnsItsSizeAndMtime) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string filePath = tempDir.Path() + "/report.pdf";
    WriteFile(filePath, "twelve bytes");

    WalkScanner scanner;
    const std::optional<FileEntry> entry = scanner.StatPath(filePath);

    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->path, filePath);
    EXPECT_EQ(entry->name, "report.pdf");
    EXPECT_EQ(entry->size, std::string("twelve bytes").size());
    EXPECT_GT(entry->lastModified, 0u);
    EXPECT_EQ(entry->attributes & kAttrDirectory, 0u);
}

// C3
TEST(WalkScanner, StatPathReturnsNothingForAMissingPathOrASymlink) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string target = tempDir.Path() + "/target.txt";
    WriteFile(target, "x");
    const std::string link = tempDir.Path() + "/link.txt";
    fs::create_symlink(target, link);

    WalkScanner scanner;
    EXPECT_FALSE(scanner.StatPath(tempDir.Path() + "/missing.txt").has_value());
    EXPECT_FALSE(scanner.StatPath(link).has_value());
    EXPECT_TRUE(scanner.StatPath(target).has_value());  // the guard above isn't vacuous
}

namespace {

// Every path in the order emitted, duplicates kept, and the threads that
// emitted them.
class RecordingSink {
public:
    void OnEntry(const FileEntry& entry) {
        std::lock_guard<std::mutex> lock(mutex_);
        paths_.push_back(entry.path);
        threads_.insert(std::this_thread::get_id());
    }
    size_t CountOf(const std::string& path) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<size_t>(std::count(paths_.begin(), paths_.end(), path));
    }
    size_t Total() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return paths_.size();
    }
    std::set<std::thread::id> Threads() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return threads_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> paths_;
    std::set<std::thread::id> threads_;
};

void ScanInto(const ScanOptions& options, RecordingSink& sink) {
    WalkScanner scanner;
    std::atomic<bool> cancel{false};
    scanner.Scan(
        options, [&](const FileEntry& entry) { sink.OnEntry(entry); },
        [](uint64_t, const std::string&) {}, cancel);
}

void WriteText(const std::string& path) {
    std::ofstream(path) << "x";
}

}  // namespace

// T2 (docs/adr/0017): a nested btrfs subvolume is a folder to the user.
TEST(WalkScanner, FilesInANestedSubvolumeAreIndexed) {
    indexed::testing::BtrfsScratch scratch;
    if (scratch.Path().empty()) {
        GTEST_SKIP() << "the build directory is not on btrfs";
    }
    ASSERT_TRUE(scratch.MakeSubvolume(scratch.Path() + "/sub"));
    fs::create_directories(scratch.Path() + "/sub/inner");
    WriteText(scratch.Path() + "/sub/inner/f.txt");

    RecordingSink sink;
    ScanOptions options;
    options.rootPaths = {scratch.Path()};
    ScanInto(options, sink);
    EXPECT_EQ(sink.CountOf(scratch.Path() + "/sub"), 1u);
    EXPECT_EQ(sink.CountOf(scratch.Path() + "/sub/inner/f.txt"), 1u);
}

// T3: a read-only subvolume (a snapshot) is listed but not searched into.
TEST(WalkScanner, ReadOnlySubvolumeIsListedButNotEntered) {
    indexed::testing::BtrfsScratch scratch;
    if (scratch.Path().empty()) {
        GTEST_SKIP() << "the build directory is not on btrfs";
    }
    const std::string snap = scratch.Path() + "/snap";
    ASSERT_TRUE(scratch.MakeSubvolume(snap));
    WriteText(snap + "/f.txt");
    ASSERT_TRUE(indexed::testing::SetSubvolumeReadOnly(snap, true));

    RecordingSink sink;
    ScanOptions options;
    options.rootPaths = {scratch.Path()};
    ScanInto(options, sink);
    EXPECT_EQ(sink.CountOf(snap), 1u);
    EXPECT_EQ(sink.CountOf(snap + "/f.txt"), 0u);
}

// T4: a bind mount inside a root shows files that already have a path there;
// it is listed as a folder but its contents are not indexed a second time.
TEST(WalkScanner, BindMountInsideARootIsListedButNotEnteredAgain) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string root = tempDir.Path();
    fs::create_directories(root + "/source");
    fs::create_directories(root + "/view");
    WriteText(root + "/source/f.txt");

    const int result = indexed::testing::RunWithPrivateMounts([&] {
        if (!indexed::testing::BindMount(root + "/source", root + "/view")) {
            return indexed::testing::kNamespaceUnavailable;
        }
        RecordingSink sink;
        ScanOptions options;
        options.rootPaths = {root};
        ScanInto(options, sink);
        return sink.CountOf(root + "/source/f.txt") == 1 && sink.CountOf(root + "/view") == 1 &&
                       sink.CountOf(root + "/view/f.txt") == 0
                   ? 0
                   : 1;
    });
    if (result == indexed::testing::kNamespaceUnavailable) {
        GTEST_SKIP() << "user and mount namespaces unavailable";
    }
    EXPECT_EQ(result, 0);
}

// T9: a selected root that is its own mount, inside another selected root
// (like /home inside /), is indexed, and nothing is indexed twice.
TEST(WalkScanner, SelectedRootOnAnotherMountInsideARootIsIndexedOnce) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    const std::string root = tempDir.Path();
    fs::create_directories(root + "/m");
    WriteText(root + "/a.txt");

    const int result = indexed::testing::RunWithPrivateMounts([&] {
        if (!indexed::testing::MountTmpfs(root + "/m")) {
            return indexed::testing::kNamespaceUnavailable;
        }
        fs::create_directories(root + "/m/inner");
        WriteText(root + "/m/inner/b.txt");
        RecordingSink sink;
        ScanOptions options;
        options.rootPaths = {root, root + "/m"};
        ScanInto(options, sink);
        const int failed = !(sink.CountOf(root + "/a.txt") == 1 && sink.CountOf(root + "/m") == 1 &&
                             sink.CountOf(root + "/m/inner") == 1 &&
                             sink.CountOf(root + "/m/inner/b.txt") == 1 && sink.Total() == 4);
        return failed;
    });
    if (result == indexed::testing::kNamespaceUnavailable) {
        GTEST_SKIP() << "user and mount namespaces unavailable";
    }
    EXPECT_EQ(result, 0);
}

// T7 (scanner side): a walk root the user did not select (a folder moved in
// while monitoring) is entered only where a walk from its parent would be.
TEST(WalkScanner, UnselectedRootIsEnteredOnlyWhereAWalkWould) {
    indexed::testing::BtrfsScratch scratch;
    if (scratch.Path().empty()) {
        GTEST_SKIP() << "the build directory is not on btrfs";
    }
    const std::string sub = scratch.Path() + "/sub";
    const std::string snap = scratch.Path() + "/snap";
    ASSERT_TRUE(scratch.MakeSubvolume(sub));
    ASSERT_TRUE(scratch.MakeSubvolume(snap));
    WriteText(sub + "/f.txt");
    WriteText(snap + "/f.txt");
    ASSERT_TRUE(indexed::testing::SetSubvolumeReadOnly(snap, true));

    RecordingSink subSink;
    ScanOptions subOptions;
    subOptions.rootPaths = {sub};
    subOptions.rootsAreSelected = false;
    ScanInto(subOptions, subSink);
    EXPECT_EQ(subSink.CountOf(sub + "/f.txt"), 1u);

    RecordingSink snapSink;
    ScanOptions snapOptions;
    snapOptions.rootPaths = {snap};
    snapOptions.rootsAreSelected = false;
    ScanInto(snapOptions, snapSink);
    EXPECT_EQ(snapSink.Total(), 0u);

    // A selected root is the user's choice and is always walked.
    RecordingSink selectedSink;
    ScanOptions selectedOptions;
    selectedOptions.rootPaths = {snap};
    ScanInto(selectedOptions, selectedSink);
    EXPECT_EQ(selectedSink.CountOf(snap + "/f.txt"), 1u);
}

// T18: a small walk (a folder moved in while monitoring) starts no threads.
TEST(WalkScanner, FolderWithoutSubfoldersIsWalkedOnTheCallingThread) {
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    for (int i = 0; i < 20; ++i) {
        WriteText(tempDir.Path() + "/f" + std::to_string(i));
    }
    RecordingSink sink;
    ScanOptions options;
    options.rootPaths = {tempDir.Path()};
    ScanInto(options, sink);
    EXPECT_EQ(sink.Total(), 20u);
    EXPECT_EQ(sink.Threads(), std::set<std::thread::id>{std::this_thread::get_id()});
}

TEST(WalkScanner, ManySubfoldersAreStillWalkedOnSeveralThreads) {
    if (std::thread::hardware_concurrency() < 2) {
        GTEST_SKIP() << "one CPU";
    }
    TempDir tempDir;
    ASSERT_FALSE(tempDir.Path().empty());
    for (int d = 0; d < 200; ++d) {
        const std::string dir = tempDir.Path() + "/d" + std::to_string(d);
        fs::create_directories(dir);
        for (int f = 0; f < 20; ++f) {
            WriteText(dir + "/f" + std::to_string(f));
        }
    }
    RecordingSink sink;
    ScanOptions options;
    options.rootPaths = {tempDir.Path()};
    ScanInto(options, sink);
    EXPECT_EQ(sink.Total(), 200u * 21u);
    EXPECT_GT(sink.Threads().size(), 1u);
}

// Someone who can write to an indexed folder swaps a subfolder for a link
// while the scan runs. Following it would index a place the user excluded or
// never chose, and as the root helper, one they may not even read.
TEST(WalkScanner, FolderReplacedByALinkDuringTheScanIsNotFollowed) {
    indexed::testing::ScratchDir scratch("walkswap");
    const std::string root = scratch.Path() + "/root";
    fs::create_directories(root + "/sub/deep");
    fs::create_directories(scratch.Path() + "/secret/deep");
    std::ofstream(scratch.Path() + "/secret/secret.txt") << "x";
    std::ofstream(scratch.Path() + "/secret/deep/secret.txt") << "x";

    ScanOptions options;
    options.rootPaths = {root};
    CollectingSink sink;
    std::atomic<bool> cancel{false};
    std::once_flag swapped;
    WalkScanner().Scan(
        options,
        [&](const FileEntry& entry) {
            sink.OnEntry(entry);
            // Reported while its parent is being listed, before it is opened.
            if (entry.path == root + "/sub") {
                std::call_once(swapped, [&]() {
                    fs::rename(root + "/sub", scratch.Path() + "/moved");
                    fs::create_directory_symlink(scratch.Path() + "/secret", root + "/sub");
                });
            }
        },
        [&](uint64_t found, const std::string& dir) { sink.OnProgress(found, dir); }, cancel);

    EXPECT_TRUE(sink.Contains(root + "/sub"));
    EXPECT_FALSE(sink.AnyPathStartsWith(root + "/sub/"));
}

TEST(WalkScanner, StatPathThroughAFolderReplacedByALinkReturnsNothing) {
    indexed::testing::ScratchDir scratch("statswap");
    fs::create_directories(scratch.Path() + "/real");
    std::ofstream(scratch.Path() + "/real/f.txt") << "x";
    fs::create_directory_symlink(scratch.Path() + "/real", scratch.Path() + "/link");

    WalkScanner scanner;
    EXPECT_TRUE(scanner.StatPath(scratch.Path() + "/real/f.txt").has_value());
    EXPECT_FALSE(scanner.StatPath(scratch.Path() + "/link/f.txt").has_value());
}

// As for a folder moved in while monitoring: by the time it is walked it may
// be a link.
TEST(WalkScanner, UnselectedRootThatIsALinkIsNotWalked) {
    indexed::testing::ScratchDir scratch("rootswap");
    fs::create_directories(scratch.Path() + "/real");
    std::ofstream(scratch.Path() + "/real/f.txt") << "x";
    fs::create_directory_symlink(scratch.Path() + "/real", scratch.Path() + "/link");

    ScanOptions options;
    options.rootPaths = {scratch.Path() + "/link"};
    options.rootsAreSelected = false;
    CollectingSink sink;
    std::atomic<bool> cancel{false};
    WalkScanner().Scan(
        options, [&](const FileEntry& entry) { sink.OnEntry(entry); },
        [](uint64_t, const std::string&) {}, cancel);
    EXPECT_EQ(sink.Count(), 0u);
}
