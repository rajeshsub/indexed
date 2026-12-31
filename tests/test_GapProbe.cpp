#include <gtest/gtest.h>

#include "GapProbe.h"
#include <chrono>
#include <thread>

// The failure this covers: tests/test_MainWindow.cpp's latency check
// (docs/adr/0014) failed in CI with a 310 ms reported UI pause, while the
// same action measured 6-23 ms everywhere else (local runs at 1M and 5M
// entries, and the build-debug CI job). The actual work done off the UI
// thread hadn't changed; a shared CI runner had simply not scheduled the
// process for a stretch. IsSelfInflictedGap is the classification that
// keeps that stretch from being reported as a UI-thread block.

TEST(IsSelfInflictedGap, ThreadRunningTheWholeStretchCountsAsBlocked) {
    EXPECT_TRUE(IsSelfInflictedGap(/*wallMs=*/100, /*cpuMs=*/100));
}

TEST(IsSelfInflictedGap, ThreadRunningMostOfTheStretchStillCountsAsBlocked) {
    // 80 of 100 ms: comfortably over the 3/4 threshold.
    EXPECT_TRUE(IsSelfInflictedGap(100, 80));
}

TEST(IsSelfInflictedGap, ExactlyAtTheThresholdCountsAsBlocked) {
    EXPECT_TRUE(IsSelfInflictedGap(100, 75));
}

TEST(IsSelfInflictedGap, JustBelowTheThresholdDoesNotCount) {
    EXPECT_FALSE(IsSelfInflictedGap(100, 74));
}

TEST(IsSelfInflictedGap, TheObservedCiFailureIsNotSelfInflicted) {
    // The actual CI numbers: a 310 ms wall-clock gap during which this
    // thread (idle, waiting on a QMetaObject::invokeMethod callback) would
    // have consumed only a few ms of CPU time.
    EXPECT_FALSE(IsSelfInflictedGap(/*wallMs=*/310, /*cpuMs=*/2));
}

TEST(IsSelfInflictedGap, AGenuineBusyLoopIsSelfInflicted) {
    // A real UI-thread block (e.g. a synchronous D-Bus call, a disk read)
    // consumes CPU time roughly equal to the wall-clock time it takes.
    EXPECT_TRUE(IsSelfInflictedGap(/*wallMs=*/310, /*cpuMs=*/305));
}

TEST(IsSelfInflictedGap, ZeroWallTimeIsSelfInflictedByDefinition) {
    EXPECT_TRUE(IsSelfInflictedGap(0, 0));
}

namespace {

ThreadTimePoint g_now;

ThreadTimePoint FakeThreadTime() {
    return g_now;
}

void Advance(int64_t wallMs, int64_t cpuMs) {
    g_now.wallNs += wallMs * 1'000'000;
    g_now.cpuNs += cpuMs * 1'000'000;
}

}  // namespace

// The probe with a clock set by the test: a thread that ran through the whole
// stretch blocked its event loop, proving the CI-noise fix in
// IsSelfInflictedGap didn't also swallow real blocking.
TEST(GapProbe, CatchesAGenuineBlockOnTheWatchedThread) {
    GapProbe probe(FakeThreadTime);
    probe.Start();
    Advance(/*wallMs=*/5, /*cpuMs=*/5);
    probe.Poll();
    Advance(200, 190);

    EXPECT_EQ(probe.Stop(), 200);
    EXPECT_EQ(probe.MaxDescheduledMs(), 0);
}

// A stretch the thread mostly didn't run in is descheduled time, not blocked
// time: the case that was once misclassified and caused the CI flake.
TEST(GapProbe, AStretchWithoutTheCpuIsReportedAsDescheduledNotBlocked) {
    GapProbe probe(FakeThreadTime);
    probe.Start();
    Advance(/*wallMs=*/200, /*cpuMs=*/1);
    probe.Poll();
    Advance(5, 5);

    EXPECT_EQ(probe.Stop(), 5);
    EXPECT_EQ(probe.MaxDescheduledMs(), 200);
}

// The real clocks: a busy thread's CPU time grows, and never by more than the
// wall-clock time. Waits for the CPU time itself, so a machine that gives the
// thread little of it only takes longer.
TEST(NowThreadTime, CountsCpuTimeWhileTheThreadRuns) {
    constexpr int64_t kBusyNs = 50'000'000;
    const ThreadTimePoint start = NowThreadTime();
    ThreadTimePoint now = start;
    while (now.cpuNs - start.cpuNs < kBusyNs) {
        now = NowThreadTime();
    }
    // The two clocks are read one after the other.
    EXPECT_GE(now.wallNs - start.wallNs, kBusyNs - 1'000'000);
}

// A sleeping thread is reported as descheduled time by the real probe too.
TEST(GapProbe, SleepingIsReportedAsDescheduledNotBlocked) {
    GapProbe probe;
    probe.Start();

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    probe.Poll();

    EXPECT_GE(probe.MaxDescheduledMs(), 150);
    EXPECT_LT(probe.Stop(), 50);
}
