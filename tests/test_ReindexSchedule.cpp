#include <gtest/gtest.h>

#include "indexer/ReindexSchedule.h"
#include <cstdint>
#include <limits>

using indexed::IsReindexDue;
using indexed::StaleThresholdSeconds;

namespace {
constexpr uint64_t kHour = 3600;
}  // namespace

// G2: the age comes from the caller's clock, so the rule is tested at
// exact boundaries without waiting.
TEST(ReindexSchedule, DueOnceTheIndexIsAsOldAsTheInterval) {
    EXPECT_FALSE(IsReindexDue(0, 48));
    EXPECT_FALSE(IsReindexDue(48 * kHour - 1, 48));
    EXPECT_TRUE(IsReindexDue(48 * kHour, 48));
    EXPECT_TRUE(IsReindexDue(400 * kHour, 48));
    EXPECT_TRUE(IsReindexDue(kHour, 1));
}

TEST(ReindexSchedule, ManualOnlyIsNeverDue) {
    EXPECT_FALSE(IsReindexDue(0, 0));
    EXPECT_FALSE(IsReindexDue(10'000 * kHour, 0));
    EXPECT_FALSE(IsReindexDue(std::numeric_limits<uint64_t>::max(), 0));
}

// G3 (gaps.md #14): "Manual only" used to become a 0-second threshold, so
// every startup rescanned instead of loading the saved index.
TEST(ReindexSchedule, ManualOnlyNeverTreatsTheSavedIndexAsStale) {
    EXPECT_EQ(StaleThresholdSeconds(0), std::numeric_limits<uint64_t>::max());
    EXPECT_EQ(StaleThresholdSeconds(48), 48 * kHour);
    EXPECT_EQ(StaleThresholdSeconds(1), kHour);
}
