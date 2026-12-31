#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include "FsFixtures.h"
#include "platform/SafePath.h"
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace fs = std::filesystem;
using namespace indexed;
using indexed::testing::ScratchDir;

namespace {

// <scratch>/real/sub/f.txt and <scratch>/other/sub/f.txt.
class SafePathTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_FALSE(scratch_.Path().empty());
        for (const char* top : {"/real", "/other"}) {
            fs::create_directories(scratch_.Path() + top + "/sub");
            std::ofstream(scratch_.Path() + top + "/sub/f.txt") << top;
        }
    }

    // What somebody does to redirect an indexed path: real/ becomes a link to
    // other/, so real/sub/f.txt now names a different file.
    void ReplaceRealByLink() {
        fs::rename(scratch_.Path() + "/real", scratch_.Path() + "/moved");
        fs::create_directory_symlink(scratch_.Path() + "/other", scratch_.Path() + "/real");
    }

    ScratchDir scratch_{"safepath"};
};

}  // namespace

TEST_F(SafePathTest, OpensAFolderReachedWithoutLinks) {
    for (auto* open : {&OpenDirectoryNoSymlinks, &OpenDirectoryByComponents}) {
        const int fd = open(scratch_.Path() + "/real/sub", O_RDONLY);
        ASSERT_GE(fd, 0);
        struct stat opened{};
        struct stat expected{};
        ASSERT_EQ(fstat(fd, &opened), 0);
        ASSERT_EQ(stat((scratch_.Path() + "/real/sub").c_str(), &expected), 0);
        EXPECT_EQ(opened.st_ino, expected.st_ino);
        EXPECT_NE(fcntl(fd, F_GETFD) & FD_CLOEXEC, 0);
        close(fd);

        const int root = open("/", O_RDONLY);
        EXPECT_GE(root, 0);
        close(root);
    }
}

TEST_F(SafePathTest, RefusesALinkInAnyComponent) {
    ReplaceRealByLink();
    for (auto* open : {&OpenDirectoryNoSymlinks, &OpenDirectoryByComponents}) {
        errno = 0;
        EXPECT_EQ(open(scratch_.Path() + "/real/sub", O_RDONLY), -1);  // in the middle
        EXPECT_EQ(errno, ELOOP);
        errno = 0;
        EXPECT_EQ(open(scratch_.Path() + "/real", O_RDONLY), -1);  // at the end
        EXPECT_EQ(errno, ELOOP);
    }
}

TEST_F(SafePathTest, RefusesAnythingButAFolder) {
    for (auto* open : {&OpenDirectoryNoSymlinks, &OpenDirectoryByComponents}) {
        errno = 0;
        EXPECT_EQ(open(scratch_.Path() + "/real/sub/f.txt", O_RDONLY), -1);
        EXPECT_EQ(errno, ENOTDIR);
        errno = 0;
        EXPECT_EQ(open(scratch_.Path() + "/real/none", O_RDONLY), -1);
        EXPECT_EQ(errno, ENOENT);
    }
}

TEST_F(SafePathTest, RemovesAFileAnEmptyFolderAndALinkItself) {
    const std::string dir = scratch_.Path() + "/real";
    fs::create_directory(dir + "/empty");
    fs::create_symlink(dir + "/sub/f.txt", dir + "/link");

    EXPECT_EQ(RemovePermanently(dir + "/empty"), std::nullopt);
    EXPECT_FALSE(fs::exists(dir + "/empty"));
    EXPECT_EQ(RemovePermanently(dir + "/link"), std::nullopt);
    EXPECT_FALSE(fs::is_symlink(dir + "/link"));
    EXPECT_TRUE(fs::exists(dir + "/sub/f.txt"));  // the link's target stays
    EXPECT_EQ(RemovePermanently(dir + "/sub/f.txt"), std::nullopt);
    EXPECT_FALSE(fs::exists(dir + "/sub/f.txt"));
}

TEST_F(SafePathTest, SaysWhyItRemovedNothing) {
    EXPECT_TRUE(RemovePermanently(scratch_.Path() + "/real").has_value());  // not empty
    EXPECT_TRUE(fs::exists(scratch_.Path() + "/real/sub/f.txt"));
    EXPECT_TRUE(RemovePermanently(scratch_.Path() + "/real/none").has_value());
}

// The path was indexed as a real folder. Deleting must not follow the link
// put in its place and remove the other folder's file.
TEST_F(SafePathTest, RemovesNothingThroughAFolderReplacedByALink) {
    const std::string path = scratch_.Path() + "/real/sub/f.txt";
    EXPECT_EQ(CheckParentFolder(path), std::nullopt);
    ReplaceRealByLink();

    EXPECT_TRUE(CheckParentFolder(path).has_value());
    EXPECT_TRUE(RemovePermanently(path).has_value());
    EXPECT_TRUE(fs::exists(scratch_.Path() + "/other/sub/f.txt"));
}
