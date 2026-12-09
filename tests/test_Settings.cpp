#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include "settings/Logger.h"
#include "settings/Settings.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

using indexed::LogLevel;
using indexed::Settings;

namespace {

std::string TempFilePath(const std::string& name) {
    return ::testing::TempDir() + "indexed_test_settings_" + name + ".conf";
}

bool Contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

}  // namespace

TEST(Settings, MissingFileLoadsAllDefaults) {
    Settings settings(TempFilePath("does_not_exist_xyz"), "/home/testuser");
    ASSERT_TRUE(settings.Load());

    EXPECT_TRUE(settings.SelectedRoots().empty());
    EXPECT_EQ(settings.ReindexIntervalHours(), 48);
    EXPECT_FALSE(settings.UseRegex());
    EXPECT_FALSE(settings.CaseSensitive());
    EXPECT_FALSE(settings.WholeWord());
    EXPECT_FALSE(settings.MatchPath());
    EXPECT_FALSE(settings.IgnoreDiacritics());
    EXPECT_FALSE(settings.FirstRunComplete());

    // Fresh install -> ExcludedPaths materializes from the default list.
    EXPECT_EQ(settings.ExcludedPaths(), Settings::DefaultExcludedPaths("/home/testuser"));
}

TEST(Settings, DefaultExcludedPathsContainsExpectedSystemNoiseAndExpandsHome) {
    std::vector<std::string> defaults = Settings::DefaultExcludedPaths("/home/testuser");

    EXPECT_TRUE(Contains(defaults, "/proc"));
    EXPECT_TRUE(Contains(defaults, "/sys"));
    EXPECT_TRUE(Contains(defaults, "/dev"));
    EXPECT_TRUE(Contains(defaults, "/run"));
    EXPECT_TRUE(Contains(defaults, "/tmp"));
    EXPECT_TRUE(Contains(defaults, "/var/cache"));
    EXPECT_TRUE(Contains(defaults, "/var/tmp"));
    EXPECT_TRUE(Contains(defaults, "/var/lib/docker"));
    EXPECT_TRUE(Contains(defaults, "/var/lib/containers"));
    EXPECT_TRUE(Contains(defaults, "/snap"));
    EXPECT_TRUE(Contains(defaults, "/var/lib/flatpak"));
    EXPECT_TRUE(Contains(defaults, "/lost+found"));

    // `~` expanded against the supplied home directory.
    EXPECT_TRUE(Contains(defaults, "/home/testuser/.cache"));
    EXPECT_TRUE(Contains(defaults, "/home/testuser/.local/share/Trash"));
    EXPECT_TRUE(Contains(defaults, "/home/testuser/.local/share/containers"));
    EXPECT_TRUE(Contains(defaults, "/home/testuser/.var/app"));

    // Must NOT broadly exclude general user directories.
    EXPECT_FALSE(Contains(defaults, "/home/testuser/.config"));
    EXPECT_FALSE(Contains(defaults, "/home/testuser/.local/share"));
}

TEST(Settings, SaveThenLoadRoundTripsAllFields) {
    const std::string path = TempFilePath("roundtrip");
    std::filesystem::remove(path);

    {
        Settings settings(path, "/home/testuser");
        ASSERT_TRUE(settings.Load());
        settings.SetSelectedRoots({"/home/testuser/Documents", "/mnt/data"});
        settings.SetExcludedPaths({"/proc", "/sys"});
        settings.SetReindexIntervalHours(0);
        settings.SetUseRegex(true);
        settings.SetCaseSensitive(true);
        settings.SetWholeWord(true);
        settings.SetMatchPath(true);
        settings.SetIgnoreDiacritics(true);
        settings.SetFirstRunComplete(true);
        ASSERT_TRUE(settings.Save());
    }
    {
        Settings settings(path, "/home/testuser");
        ASSERT_TRUE(settings.Load());
        EXPECT_EQ(settings.SelectedRoots(),
                  (std::vector<std::string>{"/home/testuser/Documents", "/mnt/data"}));
        EXPECT_EQ(settings.ExcludedPaths(), (std::vector<std::string>{"/proc", "/sys"}));
        EXPECT_EQ(settings.ReindexIntervalHours(), 0);
        EXPECT_TRUE(settings.UseRegex());
        EXPECT_TRUE(settings.CaseSensitive());
        EXPECT_TRUE(settings.WholeWord());
        EXPECT_TRUE(settings.MatchPath());
        EXPECT_TRUE(settings.IgnoreDiacritics());
        EXPECT_TRUE(settings.FirstRunComplete());
    }

    std::filesystem::remove(path);
}

TEST(Settings, SavedEmptyExcludedPathsIsNotReplacedByDefaultsOnNextLoad) {
    const std::string path = TempFilePath("saved_empty_excludes");
    std::filesystem::remove(path);

    {
        Settings settings(path, "/home/testuser");
        ASSERT_TRUE(settings.Load());
        settings.SetExcludedPaths({});  // user deliberately clears the list
        ASSERT_TRUE(settings.Save());
    }
    {
        Settings settings(path, "/home/testuser");
        ASSERT_TRUE(settings.Load());
        // Must stay empty -- defaults are only injected when the key was
        // never saved, not whenever the saved list happens to be empty.
        EXPECT_TRUE(settings.ExcludedPaths().empty());
    }

    std::filesystem::remove(path);
}

TEST(Settings, SaveRejectsSelectedRootContainingLiteralNewline) {
    const std::string path = TempFilePath("reject_newline_root");
    std::filesystem::remove(path);

    Settings settings(path, "/home/testuser");
    ASSERT_TRUE(settings.Load());
    settings.SetSelectedRoots({"/home/testuser/bad\nname"});

    EXPECT_FALSE(settings.Save());
    EXPECT_FALSE(settings.LastError().empty());
    // Rejected save must not have written a file at all.
    EXPECT_FALSE(std::filesystem::exists(path));
}

TEST(Settings, SaveRejectsExcludedPathContainingLiteralNewline) {
    const std::string path = TempFilePath("reject_newline_excluded");
    std::filesystem::remove(path);

    Settings settings(path, "/home/testuser");
    ASSERT_TRUE(settings.Load());
    settings.SetExcludedPaths({"/valid", "/bad\npath"});

    EXPECT_FALSE(settings.Save());
    EXPECT_FALSE(settings.LastError().empty());
    EXPECT_FALSE(std::filesystem::exists(path));
}

TEST(Settings, MultipleRootsAndExcludedPathsSurviveNewlineJoinRoundTrip) {
    const std::string path = TempFilePath("multi_roundtrip");
    std::filesystem::remove(path);

    std::vector<std::string> roots = {"/a", "/b/c", "/d e f"};
    std::vector<std::string> excludes = {"/proc", "/sys", "/home/testuser/.cache"};

    {
        Settings settings(path, "/home/testuser");
        ASSERT_TRUE(settings.Load());
        settings.SetSelectedRoots(roots);
        settings.SetExcludedPaths(excludes);
        ASSERT_TRUE(settings.Save());
    }
    {
        Settings settings(path, "/home/testuser");
        ASSERT_TRUE(settings.Load());
        EXPECT_EQ(settings.SelectedRoots(), roots);
        EXPECT_EQ(settings.ExcludedPaths(), excludes);
    }

    std::filesystem::remove(path);
}

TEST(Settings, SetSelectedRootsKeepsNestedEntriesAndDropsDuplicates) {
    Settings settings(TempFilePath("collapse_setter"), "/home/testuser");
    ASSERT_TRUE(settings.Load());

    settings.SetSelectedRoots(
        {"/no-such-root/home", "/no-such-root", "/no-such-root/home/", "/no-such-root"});

    EXPECT_EQ(settings.SelectedRoots(),
              (std::vector<std::string>{"/no-such-root", "/no-such-root/home"}));
}

// T10, revised after review (docs/adr/0017): whether a nested root is
// redundant depends on what is mounted when it is used, so the selection is
// stored as chosen. A drive's mount point is a plain folder while the drive
// is unplugged; collapsing then would lose the drive for good on the next
// save.
TEST(Settings, NestedRootSurvivesSaveAndLoadWhateverIsMounted) {
    const std::string base = ::testing::TempDir() + "indexed_test_settings_mount_" +
                             std::to_string(static_cast<long>(getpid()));
    std::filesystem::remove_all(base);
    ASSERT_TRUE(std::filesystem::create_directories(base + "/media/usb"));
    const std::string confPath = TempFilePath("nested_mount");
    std::filesystem::remove(confPath);
    const std::vector<std::string> both{base, base + "/media/usb"};

    Settings saved(confPath, "/home/testuser");
    ASSERT_TRUE(saved.Load());
    saved.SetSelectedRoots(both);
    EXPECT_EQ(saved.SelectedRoots(), both);
    ASSERT_TRUE(saved.Save());
    Settings loaded(confPath, "/home/testuser");
    ASSERT_TRUE(loaded.Load());
    EXPECT_EQ(loaded.SelectedRoots(), both);

    std::filesystem::remove(confPath);
    std::filesystem::remove_all(base);
}

TEST(Settings, LoadNormalizesRootsFromHandEditedConf) {
    const std::string path = TempFilePath("collapse_on_load");
    std::filesystem::remove(path);

    {
        std::ofstream conf(path);
        conf << "SelectedRoots=/mnt/data/sub/\\n/mnt/data\\n/mnt/data/sub\n";
    }

    Settings settings(path, "/home/testuser");
    ASSERT_TRUE(settings.Load());
    EXPECT_EQ(settings.SelectedRoots(), (std::vector<std::string>{"/mnt/data", "/mnt/data/sub"}));

    // Load must not have rewritten the file -- disk catches up only on Save().
    std::ifstream check(path);
    std::string contents((std::istreambuf_iterator<char>(check)), std::istreambuf_iterator<char>());
    EXPECT_NE(contents.find("/mnt/data/sub/\\n/mnt/data\\n/mnt/data/sub"), std::string::npos);

    std::filesystem::remove(path);
}

TEST(Settings, SaveThenLoadPersistsTheNormalizedRootList) {
    const std::string path = TempFilePath("collapse_roundtrip");
    std::filesystem::remove(path);

    {
        Settings settings(path, "/home/testuser");
        ASSERT_TRUE(settings.Load());
        settings.SetSelectedRoots({"/srv/b/", "/srv", "/srv/a", "/srv"});
        ASSERT_TRUE(settings.Save());
    }
    {
        Settings settings(path, "/home/testuser");
        ASSERT_TRUE(settings.Load());
        EXPECT_EQ(settings.SelectedRoots(), (std::vector<std::string>{"/srv", "/srv/a", "/srv/b"}));
    }

    std::filesystem::remove(path);
}

TEST(Settings, LogLevelDefaultsToWarningWhenKeyAbsent) {
    Settings settings(TempFilePath("loglevel_default"), "/home/testuser");
    ASSERT_TRUE(settings.Load());

    EXPECT_EQ(settings.LogLevel(), LogLevel::Warning);
}

TEST(Settings, SaveThenLoadRoundTripsLogLevel) {
    const std::string path = TempFilePath("loglevel_roundtrip");
    std::filesystem::remove(path);

    {
        Settings settings(path, "/home/testuser");
        ASSERT_TRUE(settings.Load());
        settings.SetLogLevel(LogLevel::Debug);
        ASSERT_TRUE(settings.Save());
    }
    {
        Settings settings(path, "/home/testuser");
        ASSERT_TRUE(settings.Load());
        EXPECT_EQ(settings.LogLevel(), LogLevel::Debug);
    }

    std::filesystem::remove(path);
}

TEST(Settings, SetLogLevelUpdatesInMemoryValueBeforeSave) {
    Settings settings(TempFilePath("loglevel_inmemory"), "/home/testuser");
    ASSERT_TRUE(settings.Load());

    settings.SetLogLevel(LogLevel::Error);

    EXPECT_EQ(settings.LogLevel(), LogLevel::Error);
}

// The root helper loads settings through an fd it has already validated
// (docs/adr/0008), by pointing Settings at /proc/self/fd/N. That must read
// exactly what the real path holds.
TEST(Settings, LoadsTheSameThroughAProcSelfFdPath) {
    const std::string path = TempFilePath("proc_fd");
    Settings original(path, "/home/testuser");
    original.SetSelectedRoots({"/media/veracrypt10", "/home/testuser"});
    original.SetExcludedPaths({"/home/testuser/.cache"});
    original.SetReindexIntervalHours(12);
    original.SetLogLevel(LogLevel::Debug);
    ASSERT_TRUE(original.Save());

    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    Settings viaFd("/proc/self/fd/" + std::to_string(fd), "/home/testuser");
    ASSERT_TRUE(viaFd.Load());
    ::close(fd);

    EXPECT_EQ(viaFd.SelectedRoots(), original.SelectedRoots());
    EXPECT_EQ(viaFd.ExcludedPaths(), original.ExcludedPaths());
    EXPECT_EQ(viaFd.ReindexIntervalHours(), 12);
    EXPECT_EQ(viaFd.LogLevel(), LogLevel::Debug);

    std::remove(path.c_str());
}
