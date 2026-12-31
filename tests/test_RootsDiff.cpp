#include <gtest/gtest.h>

#include "settings/RootsDiff.h"
#include <string>
#include <vector>

using indexed::DiffExclusions;
using indexed::ExclusionsDiff;
using Paths = std::vector<std::string>;

// None of these paths exist, so they are compared as written.
TEST(DiffExclusions, ANewExclusionHidesUnlessItWasCoveredAlready) {
    const ExclusionsDiff diff = DiffExclusions({"/x/a"}, {"/x/a", "/x/a/deep", "/x/b/"}, {"/x"});
    EXPECT_EQ(diff.hidden, (Paths{"/x/b"}));
    EXPECT_FALSE(diff.reveals);
}

TEST(DiffExclusions, DroppingAnExclusionRevealsOnlyWhatARootHolds) {
    EXPECT_TRUE(DiffExclusions({"/x/a"}, {}, {"/x"}).reveals);
    EXPECT_TRUE(DiffExclusions({"/x"}, {}, {"/x/root"}).reveals);
    EXPECT_FALSE(DiffExclusions({"/y/a"}, {}, {"/x"}).reveals);
    EXPECT_FALSE(DiffExclusions({"/x/a/deep", "/x/a"}, {"/x/a"}, {"/x"}).reveals);
}

TEST(DiffExclusions, NarrowingAnExclusionReveals) {
    const ExclusionsDiff diff = DiffExclusions({"/x/a"}, {"/x/a/deep"}, {"/x"});
    EXPECT_TRUE(diff.reveals);
    EXPECT_TRUE(diff.hidden.empty());
}

TEST(DiffExclusions, NoChangeDoesNothing) {
    const ExclusionsDiff diff = DiffExclusions({"/x/a"}, {"/x/a/"}, {"/x"});
    EXPECT_TRUE(diff.hidden.empty());
    EXPECT_FALSE(diff.reveals);
}
