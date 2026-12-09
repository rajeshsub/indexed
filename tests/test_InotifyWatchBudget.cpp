#include <gtest/gtest.h>

#include "indexer/InotifyWatchBudget.h"
#include <atomic>
#include <thread>
#include <vector>

using indexed::InotifyWatchBudget;

// D1
TEST(InotifyWatchBudget, TakesHalfOfTheSystemLimit) {
    EXPECT_EQ(InotifyWatchBudget::LimitFromSysctl("524288\n"), 262144u);
    EXPECT_EQ(InotifyWatchBudget::LimitFromSysctl("8192"), 4096u);
}

// D2
TEST(InotifyWatchBudget, UnreadableLimitFallsBackToHalfTheKernelMinimum) {
    EXPECT_EQ(InotifyWatchBudget::LimitFromSysctl(""), 4096u);
    EXPECT_EQ(InotifyWatchBudget::LimitFromSysctl("lots"), 4096u);
    EXPECT_EQ(InotifyWatchBudget::LimitFromSysctl("0\n"), 4096u);
    EXPECT_EQ(InotifyWatchBudget::LimitFromSysctl("-5"), 4096u);
}

// D3
TEST(InotifyWatchBudget, AcquireStopsAtTheLimitAndReleaseFreesASlot) {
    InotifyWatchBudget budget(2);
    EXPECT_TRUE(budget.TryAcquire());
    EXPECT_TRUE(budget.TryAcquire());
    EXPECT_FALSE(budget.TryAcquire());
    EXPECT_EQ(budget.InUse(), 2u);

    budget.Release();
    EXPECT_EQ(budget.InUse(), 1u);
    EXPECT_TRUE(budget.TryAcquire());
    EXPECT_FALSE(budget.TryAcquire());

    budget.Release(2);
    EXPECT_EQ(budget.InUse(), 0u);
}

// D4
TEST(InotifyWatchBudget, ConcurrentAcquiresNeverExceedTheLimit) {
    constexpr size_t kLimit = 1000;
    InotifyWatchBudget budget(kLimit);
    std::atomic<size_t> granted{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 500; ++i) {
                if (budget.TryAcquire()) {
                    ++granted;
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(granted.load(), kLimit);
    EXPECT_EQ(budget.InUse(), kLimit);
}

// P8: CapAt only ever lowers the limit; acquiring stops at the new cap.
TEST(InotifyWatchBudget, CapAtLowersTheLimitButNeverRaisesIt) {
    InotifyWatchBudget budget(10);
    budget.CapAt(20);
    EXPECT_EQ(budget.Limit(), 10u);
    budget.CapAt(2);
    EXPECT_EQ(budget.Limit(), 2u);
    EXPECT_TRUE(budget.TryAcquire());
    EXPECT_TRUE(budget.TryAcquire());
    EXPECT_FALSE(budget.TryAcquire());
}

// Releasing more than is held stops at zero instead of wrapping around.
TEST(InotifyWatchBudget, ReleasingMoreThanHeldStopsAtZero) {
    InotifyWatchBudget budget(4);
    ASSERT_TRUE(budget.TryAcquire());
    budget.Release(3);
    EXPECT_EQ(budget.InUse(), 0u);
    EXPECT_TRUE(budget.TryAcquire());
}

// T13: watches asked back are handed out at most once, split between takers.
TEST(InotifyWatchBudget, WatchesAskedBackAreTakenAtMostOnce) {
    InotifyWatchBudget budget(100);
    for (int i = 0; i < 30; ++i) {
        ASSERT_TRUE(budget.TryAcquire());
    }
    budget.JoinSession();
    budget.JoinSession();
    EXPECT_EQ(budget.TakeGiveBack(5), 0u);
    budget.RequestGiveBack(12, 5);  // the other watcher holds 25, root included
    EXPECT_EQ(budget.TakeGiveBack(5), 5u);
    EXPECT_EQ(budget.TakeGiveBack(10), 7u);
    EXPECT_EQ(budget.TakeGiveBack(10), 0u);
    budget.RequestGiveBack(3, 5);
    budget.RequestGiveBack(2, 5);
    EXPECT_EQ(budget.TakeGiveBack(0), 0u);
    EXPECT_EQ(budget.TakeGiveBack(100), 5u);
}

// Review: never ask for more than the other watchers hold beyond their roots,
// and forget what is still owed once no watcher is left.
TEST(InotifyWatchBudget, GiveBackIsBoundedAndForgottenWhenMonitoringStops) {
    InotifyWatchBudget budget(100);
    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(budget.TryAcquire());
    }
    budget.JoinSession();
    budget.RequestGiveBack(50, 10);  // the only watcher: nobody else can pay
    EXPECT_EQ(budget.TakeGiveBack(100), 0u);

    budget.JoinSession();
    budget.RequestGiveBack(50, 4);  // the other holds 6, one of them its root
    EXPECT_EQ(budget.TakeGiveBack(100), 5u);

    budget.RequestGiveBack(3, 4);
    budget.LeaveSession();
    budget.LeaveSession();
    budget.JoinSession();
    EXPECT_EQ(budget.TakeGiveBack(100), 0u);
}
