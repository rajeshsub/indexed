#include <gtest/gtest.h>

#include "FsFixtures.h"
#include "platform/WalkBoundary.h"
#include <filesystem>
#include <future>
#include <gtest/gtest-spi.h>
#include <optional>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using indexed::BoundaryFacts;
using indexed::WalkEnters;
using indexed::WalkEntersPath;
using namespace indexed::testing;

namespace {

// Answers the read-only question and records that it was asked.
struct SubvolumeAnswer {
    bool readOnly = false;
    bool asked = false;
    std::function<bool()> Fn() {
        return [this] {
            asked = true;
            return readOnly;
        };
    }
};

BoundaryFacts Facts(bool reported, bool mountRoot, bool sameDevice) {
    BoundaryFacts facts;
    facts.mountRootReported = reported;
    facts.isMountRoot = mountRoot;
    facts.sameDeviceAsParent = sameDevice;
    return facts;
}

}  // namespace

// T1: the rule itself.
TEST(WalkBoundary, MountPointIsNotEntered) {
    SubvolumeAnswer answer;
    EXPECT_FALSE(WalkEnters(Facts(true, true, true), answer.Fn()));
    EXPECT_FALSE(WalkEnters(Facts(true, true, false), answer.Fn()));
    EXPECT_FALSE(answer.asked);
}

TEST(WalkBoundary, OrdinaryFolderIsEnteredWithoutAskingAboutSubvolumes) {
    SubvolumeAnswer answer;
    EXPECT_TRUE(WalkEnters(Facts(true, false, true), answer.Fn()));
    EXPECT_FALSE(answer.asked);
}

TEST(WalkBoundary, SubvolumeOnTheSameMountIsEnteredUnlessReadOnly) {
    SubvolumeAnswer writable;
    EXPECT_TRUE(WalkEnters(Facts(true, false, false), writable.Fn()));
    EXPECT_TRUE(writable.asked);

    SubvolumeAnswer snapshot;
    snapshot.readOnly = true;
    EXPECT_FALSE(WalkEnters(Facts(true, false, false), snapshot.Fn()));
    EXPECT_TRUE(snapshot.asked);
}

TEST(WalkBoundary, WithoutMountPointReportsAnotherDeviceIsNotEntered) {
    SubvolumeAnswer answer;
    EXPECT_FALSE(WalkEnters(Facts(false, false, false), answer.Fn()));
    EXPECT_TRUE(WalkEnters(Facts(false, false, true), answer.Fn()));
    EXPECT_FALSE(answer.asked);
}

// The rule on real directories.
TEST(WalkBoundary, PathFormSeesMountPointsAndOrdinaryFolders) {
    const ScratchDir scratch("walkboundary");
    const std::string& dir = scratch.Path();
    ASSERT_FALSE(dir.empty());
    fs::create_directories(dir + "/plain");
    EXPECT_TRUE(WalkEntersPath(dir + "/plain"));
    EXPECT_FALSE(WalkEntersPath(dir + "/missing"));
    EXPECT_FALSE(WalkEntersPath("/proc"));  // its own filesystem, mounted on /
}

TEST(WalkBoundary, PathFormEntersASubvolumeButNotASnapshot) {
    BtrfsScratch scratch;
    if (scratch.Path().empty()) {
        GTEST_SKIP() << "the build directory is not on btrfs";
    }
    ASSERT_TRUE(scratch.MakeSubvolume(scratch.Path() + "/sub"));
    ASSERT_TRUE(scratch.MakeSubvolume(scratch.Path() + "/snap"));
    ASSERT_TRUE(SetSubvolumeReadOnly(scratch.Path() + "/snap", true));

    EXPECT_TRUE(WalkEntersPath(scratch.Path() + "/sub"));
    EXPECT_FALSE(WalkEntersPath(scratch.Path() + "/snap"));
    EXPECT_FALSE(WalkEntersPath(scratch.Path() + "/snap/"));  // its parent, not itself
    EXPECT_FALSE(indexed::IsReadOnlySubvolume(AT_FDCWD, (scratch.Path() + "/sub").c_str()));
    EXPECT_TRUE(indexed::IsReadOnlySubvolume(AT_FDCWD, (scratch.Path() + "/snap").c_str()));
}

TEST(WalkBoundary, PathFormDoesNotEnterABindMount) {
    const ScratchDir scratch("walkboundary");
    const std::string& dir = scratch.Path();
    ASSERT_FALSE(dir.empty());
    fs::create_directories(dir + "/source");
    fs::create_directories(dir + "/view");
    const int result = RunWithPrivateMounts([&] {
        if (!BindMount(dir + "/source", dir + "/view")) {
            return kNamespaceUnavailable;
        }
        return WalkEntersPath(dir + "/source") && !WalkEntersPath(dir + "/view") ? 0 : 1;
    });
    if (result == kNamespaceUnavailable) {
        GTEST_SKIP() << "user and mount namespaces unavailable";
    }
    EXPECT_EQ(result, 0);
}

// The walk form: the parent's device comes from the walk, so only the
// directory itself is statted. On entry it hands back the device its own
// children are compared with.
TEST(WalkBoundary, WalkFormUsesTheParentDeviceItIsGiven) {
    const ScratchDir scratch("walkboundary");
    const std::string& dir = scratch.Path();
    ASSERT_FALSE(dir.empty());
    fs::create_directories(dir + "/plain");
    const std::optional<dev_t> dirDev = indexed::DirectoryDevice(dir);
    ASSERT_TRUE(dirDev.has_value());
    EXPECT_EQ(indexed::DeviceIfWalkEnters(dir + "/plain", *dirDev), dirDev);
    EXPECT_FALSE(indexed::DeviceIfWalkEnters(dir + "/missing", *dirDev).has_value());
    EXPECT_FALSE(indexed::DirectoryDevice(dir + "/missing").has_value());

    const std::optional<dev_t> rootDev = indexed::DirectoryDevice("/");
    ASSERT_TRUE(rootDev.has_value());
    EXPECT_FALSE(indexed::DeviceIfWalkEnters("/proc", *rootDev).has_value());
}

TEST(WalkBoundary, WalkFormEntersASubvolumeWithItsOwnDeviceButNotASnapshot) {
    BtrfsScratch scratch;
    if (scratch.Path().empty()) {
        GTEST_SKIP() << "the build directory is not on btrfs";
    }
    ASSERT_TRUE(scratch.MakeSubvolume(scratch.Path() + "/sub"));
    ASSERT_TRUE(scratch.MakeSubvolume(scratch.Path() + "/snap"));
    ASSERT_TRUE(SetSubvolumeReadOnly(scratch.Path() + "/snap", true));
    const std::optional<dev_t> parentDev = indexed::DirectoryDevice(scratch.Path());
    ASSERT_TRUE(parentDev.has_value());

    const std::optional<dev_t> subDev =
        indexed::DeviceIfWalkEnters(scratch.Path() + "/sub", *parentDev);
    ASSERT_TRUE(subDev.has_value());
    EXPECT_NE(*subDev, *parentDev);  // its children are compared with its own device
    EXPECT_EQ(subDev, indexed::DirectoryDevice(scratch.Path() + "/sub"));
    EXPECT_FALSE(indexed::DeviceIfWalkEnters(scratch.Path() + "/snap", *parentDev).has_value());
    // The device given is the one compared: as its own parent, the snapshot
    // matches and no read-only check is made.
    const std::optional<dev_t> snapDev = indexed::DirectoryDevice(scratch.Path() + "/snap");
    ASSERT_TRUE(snapDev.has_value());
    EXPECT_EQ(indexed::DeviceIfWalkEnters(scratch.Path() + "/snap", *snapDev), snapDev);

    // The path form statxes the parent itself and hands back the device.
    EXPECT_EQ(indexed::DeviceIfWalkEntersPath(scratch.Path() + "/sub"), subDev);
    EXPECT_FALSE(indexed::DeviceIfWalkEntersPath(scratch.Path() + "/snap").has_value());
    EXPECT_FALSE(indexed::DeviceIfWalkEntersPath(scratch.Path() + "/snap/").has_value());
}

TEST(WalkBoundary, PathFormHandsBackTheDeviceOfWhatItEnters) {
    const ScratchDir scratch("walkboundary");
    const std::string& dir = scratch.Path();
    ASSERT_FALSE(dir.empty());
    fs::create_directories(dir + "/plain");
    EXPECT_EQ(indexed::DeviceIfWalkEntersPath(dir + "/plain"), indexed::DirectoryDevice(dir));
    EXPECT_FALSE(indexed::DeviceIfWalkEntersPath(dir + "/missing").has_value());
    EXPECT_FALSE(indexed::DeviceIfWalkEntersPath("/proc").has_value());
}

// The devices a walk is inside, by depth: an entry at depth d has the
// directory entered at depth d-1 (or the start, for d = 0) as its parent.
TEST(WalkBoundary, DeviceStackFollowsTheWalkDownAndBackUp) {
    indexed::WalkDeviceStack stack(10);
    EXPECT_EQ(stack.ParentOf(0), std::optional<dev_t>(10));
    stack.Entered(0, 20);
    EXPECT_EQ(stack.ParentOf(1), std::optional<dev_t>(20));
    stack.Entered(1, 30);
    EXPECT_EQ(stack.ParentOf(2), std::optional<dev_t>(30));
    EXPECT_EQ(stack.ParentOf(1), std::optional<dev_t>(20));  // a sibling of the 30

    stack.Entered(0, 40);  // back up: a sibling of the 20 is entered
    EXPECT_EQ(stack.ParentOf(0), std::optional<dev_t>(10));
    EXPECT_EQ(stack.ParentOf(1), std::optional<dev_t>(40));
    // Nothing was entered below the 40 yet, so nothing deeper has a parent.
    EXPECT_FALSE(stack.ParentOf(2).has_value());
    EXPECT_FALSE(stack.ParentOf(-1).has_value());
}

// A fork while another thread runs could leave a lock held in the child
// forever, so the namespace fixture refuses it.
TEST(WalkBoundary, NamespaceFixtureRefusesToForkWhileAnotherThreadRuns) {
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::thread other([released] { released.wait(); });
    int result = 0;
    EXPECT_NONFATAL_FAILURE(result = RunWithPrivateMounts([] { return 0; }), "threads running");
    release.set_value();
    other.join();
    EXPECT_EQ(result, -1);
}
