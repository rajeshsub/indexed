#include <gtest/gtest.h>

#include "indexer/MonitorScope.h"
#include <optional>
#include <string>

using indexed::FileChangeEvent;
using indexed::FileChangeType;
using indexed::IsInScope;
using indexed::MakeMonitorScope;
using indexed::MonitorScope;
using indexed::ScanOptions;
using indexed::ScopeEvent;

namespace {

// Paths that don't exist, so canonicalization keeps them as written.
MonitorScope HomeScope() {
    ScanOptions options;
    options.rootPaths = {"/no-such-home/user"};
    options.excludedPaths = {"/no-such-home/user/.cache", "/no-such-home/user/vm"};
    return MakeMonitorScope(options);
}

FileChangeEvent Event(FileChangeType type, std::string path, std::string oldPath = {}) {
    return FileChangeEvent{type, std::move(path), std::move(oldPath)};
}

}  // namespace

// B1
TEST(MonitorScope, EventUnderARootAndOutsideExclusionsPassesUnchanged) {
    const MonitorScope scope = HomeScope();
    const auto scoped =
        ScopeEvent(Event(FileChangeType::Modified, "/no-such-home/user/docs/a.txt"), scope);
    ASSERT_TRUE(scoped.has_value());
    EXPECT_EQ(scoped->type, FileChangeType::Modified);
    EXPECT_EQ(scoped->path, "/no-such-home/user/docs/a.txt");
    EXPECT_TRUE(IsInScope(scope, "/no-such-home/user"));
}

// B2
TEST(MonitorScope, EventInsideAnExcludedFolderIsDropped) {
    const MonitorScope scope = HomeScope();
    EXPECT_FALSE(
        ScopeEvent(Event(FileChangeType::Added, "/no-such-home/user/.cache/f/x.bin"), scope)
            .has_value());
    EXPECT_FALSE(
        ScopeEvent(Event(FileChangeType::Removed, "/no-such-home/user/vm"), scope).has_value());
}

// B3
TEST(MonitorScope, EventOutsideEveryRootIsDropped) {
    const MonitorScope scope = HomeScope();
    EXPECT_FALSE(ScopeEvent(Event(FileChangeType::Added, "/var/log/messages"), scope).has_value());
    EXPECT_FALSE(
        ScopeEvent(Event(FileChangeType::Added, "/no-such-home/userfoo/a"), scope).has_value());
}

// B4
TEST(MonitorScope, RenameLeavingTheScopeBecomesRemovedOfTheOldPath) {
    const MonitorScope scope = HomeScope();
    const auto intoExcluded = ScopeEvent(
        Event(FileChangeType::Renamed, "/no-such-home/user/.cache/a", "/no-such-home/user/docs/a"),
        scope);
    ASSERT_TRUE(intoExcluded.has_value());
    EXPECT_EQ(intoExcluded->type, FileChangeType::Removed);
    EXPECT_EQ(intoExcluded->path, "/no-such-home/user/docs/a");
    EXPECT_TRUE(intoExcluded->oldPath.empty());

    const auto outOfRoot = ScopeEvent(
        Event(FileChangeType::Renamed, "/elsewhere/a", "/no-such-home/user/docs/a"), scope);
    ASSERT_TRUE(outOfRoot.has_value());
    EXPECT_EQ(outOfRoot->type, FileChangeType::Removed);
    EXPECT_EQ(outOfRoot->path, "/no-such-home/user/docs/a");
}

// B5
TEST(MonitorScope, RenameEnteringTheScopeBecomesAddedOfTheNewPath) {
    const MonitorScope scope = HomeScope();
    const auto scoped = ScopeEvent(
        Event(FileChangeType::Renamed, "/no-such-home/user/docs/a", "/no-such-home/user/.cache/a"),
        scope);
    ASSERT_TRUE(scoped.has_value());
    EXPECT_EQ(scoped->type, FileChangeType::Added);
    EXPECT_EQ(scoped->path, "/no-such-home/user/docs/a");
    EXPECT_TRUE(scoped->oldPath.empty());
}

// B6
TEST(MonitorScope, RenameWithBothEndsOutOfScopeIsDropped) {
    const MonitorScope scope = HomeScope();
    EXPECT_FALSE(ScopeEvent(Event(FileChangeType::Renamed, "/no-such-home/user/vm/b",
                                  "/no-such-home/user/.cache/a"),
                            scope)
                     .has_value());
    EXPECT_FALSE(ScopeEvent(Event(FileChangeType::Renamed, "/var/b", "/var/a"), scope).has_value());
}

// A folder event that covers its subtree keeps that when scoping, including
// when a rename is split into a removal or an addition.
TEST(MonitorScope, SubtreeFlagSurvivesScopingAndRenameSplits) {
    const MonitorScope scope = HomeScope();
    FileChangeEvent inside =
        Event(FileChangeType::Renamed, "/no-such-home/user/b", "/no-such-home/user/a");
    inside.coversSubtree = true;
    EXPECT_TRUE(ScopeEvent(inside, scope)->coversSubtree);

    FileChangeEvent leaving =
        Event(FileChangeType::Renamed, "/no-such-home/user/.cache/a", "/no-such-home/user/a");
    leaving.coversSubtree = true;
    const auto removed = ScopeEvent(leaving, scope);
    ASSERT_TRUE(removed.has_value());
    EXPECT_EQ(removed->type, FileChangeType::Removed);
    EXPECT_TRUE(removed->coversSubtree);

    FileChangeEvent entering =
        Event(FileChangeType::Renamed, "/no-such-home/user/a", "/no-such-home/user/vm/a");
    entering.coversSubtree = true;
    const auto added = ScopeEvent(entering, scope);
    ASSERT_TRUE(added.has_value());
    EXPECT_EQ(added->type, FileChangeType::Added);
    EXPECT_TRUE(added->coversSubtree);
}
