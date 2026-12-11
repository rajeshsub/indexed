// Runs indexed-helper as root, the way pkexec does, against a scratch root
// (docs/adr/0018). Needs root and a target user: run under sudo, or under
// pkexec, which sets SUDO_UID or PKEXEC_UID. Skipped otherwise; CI runs these
// with sudo and fails if they skip.
//
// HelperElevated.BtrfsSubvolume needs a btrfs folder: INDEXED_TEST_BTRFS_DIR,
// or the test binary's own folder when that is on btrfs.

#include <gtest/gtest.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include "FsFixtures.h"
#include "storage/IndexSerializer.h"
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace indexed;
using namespace indexed::testing;

namespace {

constexpr auto kTimeout = std::chrono::seconds(30);

std::optional<uid_t> TargetUid() {
    for (const char* name : {"SUDO_UID", "PKEXEC_UID"}) {
        const char* value = std::getenv(name);
        if (value != nullptr && value[0] != '\0') {
            return static_cast<uid_t>(std::strtoul(value, nullptr, 10));
        }
    }
    return std::nullopt;
}

void WriteFile(const std::string& path, const std::string& text) {
    std::ofstream(path) << text;
}

// Hands a folder and everything in it to the target user, as the GUI's own
// files would be.
void ChownTree(const std::string& path, uid_t uid) {
    ASSERT_EQ(lchown(path.c_str(), uid, static_cast<gid_t>(-1)), 0) << path;
    for (const auto& entry : fs::recursive_directory_iterator(path)) {
        ASSERT_EQ(lchown(entry.path().c_str(), uid, static_cast<gid_t>(-1)), 0) << entry.path();
    }
}

bool WaitUntil(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return done();
}

std::string ReadFile(const std::string& path) {
    std::ifstream in(path);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

// One helper process in portable mode: a copy of the binary next to its own
// indexed.conf, so index, status and log stay in `appDir`.
class HelperRun {
public:
    HelperRun(const std::string& appDir, const std::string& root, uid_t uid) : appDir_(appDir) {
        fs::create_directory(appDir_);
        fs::copy_file(INDEXED_HELPER_BINARY, appDir_ + "/indexed-helper");
        WriteFile(appDir_ + "/indexed.conf", "LogLevel=INFO\nSelectedRoots=" + root +
                                                 "\nExcludedPaths=/proc\n"
                                                 "ReindexIntervalHours=168\nFirstRunComplete=1\n");
        ChownTree(appDir_, uid);
        fs::permissions(appDir_ + "/indexed-helper", fs::perms::owner_all);

        const std::string helper = appDir_ + "/indexed-helper";
        const std::string uidVar = "PKEXEC_UID=" + std::to_string(uid);
        std::vector<char*> argv{const_cast<char*>(helper.c_str()), nullptr};
        std::vector<char*> envp{const_cast<char*>(uidVar.c_str()), nullptr};
        if (posix_spawn(&pid_, helper.c_str(), nullptr, nullptr, argv.data(), envp.data()) != 0) {
            pid_ = -1;
        }
    }

    ~HelperRun() {
        if (pid_ > 0) {
            kill(pid_, SIGKILL);
            waitpid(pid_, nullptr, 0);
        }
    }

    HelperRun(const HelperRun&) = delete;
    HelperRun& operator=(const HelperRun&) = delete;

    bool Started() const { return pid_ > 0; }

    bool WaitUntilWatching() const {
        return WaitUntil([this]() {
            return ReadFile(appDir_ + "/indexed.status").find("State=WatchingForChanges\n") !=
                   std::string::npos;
        });
    }

    // "fanotify" or "inotify": the kind of notification fd the helper holds.
    std::string MonitorKind() const {
        std::string kind;
        for (const auto& fd : fs::directory_iterator("/proc/" + std::to_string(pid_) + "/fd")) {
            std::error_code ec;
            const std::string target = fs::read_symlink(fd.path(), ec).string();
            if (target.find("fanotify") != std::string::npos) {
                return "fanotify";
            }
            if (target.find("inotify") != std::string::npos) {
                kind = "inotify";
            }
        }
        return kind;
    }

    // Waits for the saved index to satisfy `check`.
    bool WaitForIndex(const std::function<bool(const IndexPool&)>& check) const {
        return WaitUntil([&]() {
            const IndexSerializer::LoadResult index =
                IndexSerializer::Load(appDir_ + "/indexed.idx");
            return index.success && check(index.pool);
        });
    }

    // SIGTERM, as the GUI sends on exit; returns the exit status.
    int Stop() {
        kill(pid_, SIGTERM);
        int status = -1;
        const bool exited = WaitUntil([&]() { return waitpid(pid_, &status, WNOHANG) == pid_; });
        if (!exited) {
            return -1;
        }
        pid_ = -1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }

private:
    std::string appDir_;
    pid_t pid_ = -1;
};

struct Expectation {
    std::vector<std::string> present;
    std::vector<std::string> absent;
};

bool Matches(const IndexPool& pool, const Expectation& expected) {
    const auto indexed = [&pool](const std::string& path) {
        return pool.FindByPath(path).has_value();
    };
    return std::all_of(expected.present.begin(), expected.present.end(), indexed) &&
           std::none_of(expected.absent.begin(), expected.absent.end(), indexed);
}

std::string Describe(const std::string& appDir, const Expectation& expected) {
    const IndexSerializer::LoadResult index = IndexSerializer::Load(appDir + "/indexed.idx");
    std::string text = index.success ? "" : "index did not load\n";
    for (const std::string& path : expected.present) {
        if (!index.success || !index.pool.FindByPath(path)) {
            text += "missing: " + path + "\n";
        }
    }
    for (const std::string& path : expected.absent) {
        if (index.success && index.pool.FindByPath(path)) {
            text += "unexpected: " + path + "\n";
        }
    }
    return text + ReadFile(appDir + "/indexed.log");
}

// Creates, renames, deletes and makes a new folder under `dir`, and a file
// outside the root; returns what the index should then hold.
Expectation ChangeFiles(const std::string& dir, const std::string& outside) {
    WriteFile(dir + "/added.txt", "a");
    fs::rename(dir + "/before.txt", dir + "/renamed.txt");
    fs::remove(dir + "/gone.txt");
    fs::create_directories(dir + "/newdir/x");
    WriteFile(dir + "/newdir/x/f.txt", "a");
    WriteFile(outside, "a");
    return {{dir + "/added.txt", dir + "/renamed.txt", dir + "/newdir/x/f.txt"},
            {dir + "/before.txt", dir + "/gone.txt", outside}};
}

void SeedFiles(const std::string& dir) {
    fs::create_directories(dir);
    WriteFile(dir + "/before.txt", "b");
    WriteFile(dir + "/gone.txt", "g");
}

std::string BtrfsBase() {
    const char* configured = std::getenv("INDEXED_TEST_BTRFS_DIR");
    if (configured != nullptr && configured[0] != '\0') {
        return IsOnBtrfs(configured) ? configured : "";
    }
    std::error_code ec;
    const std::string own = fs::read_symlink("/proc/self/exe", ec).parent_path().string();
    return IsOnBtrfs(own) ? own : "";
}

}  // namespace

// On a filesystem fanotify can mark whole (ext4 in CI, tmpfs locally), the
// helper uses fanotify and reports changes inside the root only.
TEST(HelperElevated, FanotifyReportsChangesInsideTheRootOnly) {
    const std::optional<uid_t> uid = TargetUid();
    if (geteuid() != 0 || !uid) {
        GTEST_SKIP() << "needs root and SUDO_UID or PKEXEC_UID";
    }
    ScratchDir scratch("helperelevated");
    const std::string root = scratch.Path() + "/root";
    SeedFiles(root);
    ChownTree(scratch.Path(), *uid);

    HelperRun helper(scratch.Path() + "/app", root, *uid);
    ASSERT_TRUE(helper.Started());
    ASSERT_TRUE(helper.WaitUntilWatching());
    EXPECT_EQ(helper.MonitorKind(), "fanotify");

    const Expectation expected = ChangeFiles(root, scratch.Path() + "/outside.txt");
    EXPECT_TRUE(helper.WaitForIndex([&](const IndexPool& pool) { return Matches(pool, expected); }))
        << Describe(scratch.Path() + "/app", expected);
    EXPECT_EQ(helper.Stop(), 0);
}

// A root that is a btrfs subvolume can't take a filesystem-wide fanotify mark
// (EXDEV), so the helper falls back to inotify. A nested subvolume is watched
// too; a read-only one (a snapshot) is listed but not searched into.
TEST(HelperElevated, BtrfsSubvolumeFallsBackToInotifyAndFollowsNestedSubvolumes) {
    const std::optional<uid_t> uid = TargetUid();
    if (geteuid() != 0 || !uid) {
        GTEST_SKIP() << "needs root and SUDO_UID or PKEXEC_UID";
    }
    const std::string base = BtrfsBase();
    if (base.empty()) {
        GTEST_SKIP() << "needs INDEXED_TEST_BTRFS_DIR or a test binary on btrfs";
    }
    const std::string scratch = MakeScratchDir(base, "helperelevated_btrfs");
    ASSERT_FALSE(scratch.empty());
    const std::string root = scratch + "/root";
    const std::string snapshot = root + "/snap";
    struct Cleanup {
        std::string scratch;
        std::string snapshot;
        ~Cleanup() {
            SetSubvolumeReadOnly(snapshot, false);
            std::error_code ec;
            fs::remove_all(scratch, ec);
        }
    } cleanup{scratch, snapshot};

    ASSERT_TRUE(CreateSubvolume(root));
    SeedFiles(root + "/plain");
    ASSERT_TRUE(CreateSubvolume(root + "/sub"));
    SeedFiles(root + "/sub/inner");
    ASSERT_TRUE(CreateSubvolume(snapshot));
    SeedFiles(snapshot + "/inner");
    ChownTree(scratch, *uid);
    ASSERT_TRUE(SetSubvolumeReadOnly(snapshot, true));

    HelperRun helper(scratch + "/app", root, *uid);
    ASSERT_TRUE(helper.Started());
    ASSERT_TRUE(helper.WaitUntilWatching());
    EXPECT_EQ(helper.MonitorKind(), "inotify");

    Expectation expected = ChangeFiles(root + "/plain", scratch + "/outside.txt");
    const Expectation nested = ChangeFiles(root + "/sub/inner", scratch + "/outside2.txt");
    expected.present.insert(expected.present.end(), nested.present.begin(), nested.present.end());
    expected.absent.insert(expected.absent.end(), nested.absent.begin(), nested.absent.end());
    expected.present.push_back(snapshot);
    expected.absent.push_back(snapshot + "/inner/before.txt");
    EXPECT_TRUE(helper.WaitForIndex([&](const IndexPool& pool) { return Matches(pool, expected); }))
        << Describe(scratch + "/app", expected);
    EXPECT_EQ(helper.Stop(), 0);
}
