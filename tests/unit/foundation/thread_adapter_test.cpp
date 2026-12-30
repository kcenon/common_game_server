#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/job_scheduler.hpp"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace cgs::foundation;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// ErrorCode: Thread subsystem lookup
// ---------------------------------------------------------------------------

TEST(ThreadErrorCodeTest, SubsystemLookup) {
    EXPECT_EQ(errorSubsystem(ErrorCode::ThreadError), "Thread");
    EXPECT_EQ(errorSubsystem(ErrorCode::JobScheduleFailed), "Thread");
    EXPECT_EQ(errorSubsystem(ErrorCode::JobNotFound), "Thread");
    EXPECT_EQ(errorSubsystem(ErrorCode::JobCancelled), "Thread");
    EXPECT_EQ(errorSubsystem(ErrorCode::JobTimeout), "Thread");
    EXPECT_EQ(errorSubsystem(ErrorCode::JobDependencyFailed), "Thread");
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

TEST(GameJobSchedulerTest, DefaultConstruction) {
    GameJobScheduler scheduler;
    // Should not crash; pool is started with hardware_concurrency threads.
}

TEST(GameJobSchedulerTest, CustomThreadCount) {
    GameJobScheduler scheduler(2);
    auto result = scheduler.schedule([] {});
    ASSERT_TRUE(result.is_ok());
    auto waitResult = scheduler.wait(result.value());
    EXPECT_TRUE(waitResult.is_ok());
}

TEST(GameJobSchedulerTest, MoveConstruction) {
    GameJobScheduler a(2);
    GameJobScheduler b(std::move(a));
    auto result = b.schedule([] {});
    ASSERT_TRUE(result.is_ok());
    auto waitResult = b.wait(result.value());
    EXPECT_TRUE(waitResult.is_ok());
}

TEST(GameJobSchedulerTest, MoveAssignment) {
    GameJobScheduler a(2);
    GameJobScheduler b(2);
    b = std::move(a);
    auto result = b.schedule([] {});
    ASSERT_TRUE(result.is_ok());
    auto waitResult = b.wait(result.value());
    EXPECT_TRUE(waitResult.is_ok());
}

// ---------------------------------------------------------------------------
// Basic scheduling
// ---------------------------------------------------------------------------

TEST(GameJobSchedulerTest, ScheduleAndWaitSingleJob) {
    GameJobScheduler scheduler(2);
    std::atomic<bool> executed{false};

    auto result = scheduler.schedule([&] { executed.store(true); });
    ASSERT_TRUE(result.is_ok());

    auto waitResult = scheduler.wait(result.value());
    EXPECT_TRUE(waitResult.is_ok());
    EXPECT_TRUE(executed.load());
}

TEST(GameJobSchedulerTest, ScheduleMultipleJobs) {
    GameJobScheduler scheduler(4);
    constexpr int kJobs = 50;
    std::atomic<int> counter{0};

    std::vector<GameJobScheduler::JobId> ids;
    for (int i = 0; i < kJobs; ++i) {
        auto result = scheduler.schedule([&] { counter.fetch_add(1); });
        ASSERT_TRUE(result.is_ok());
        ids.push_back(result.value());
    }

    for (auto id : ids) {
        auto waitResult = scheduler.wait(id);
        EXPECT_TRUE(waitResult.is_ok());
    }
    EXPECT_EQ(counter.load(), kJobs);
}

TEST(GameJobSchedulerTest, JobReturnsUniqueIds) {
    GameJobScheduler scheduler(2);
    auto r1 = scheduler.schedule([] {});
    auto r2 = scheduler.schedule([] {});
    ASSERT_TRUE(r1.is_ok());
    ASSERT_TRUE(r2.is_ok());
    EXPECT_NE(r1.value(), r2.value());
}

// ---------------------------------------------------------------------------
// Priority levels
// ---------------------------------------------------------------------------

TEST(GameJobSchedulerTest, AllPriorityLevelsAccepted) {
    GameJobScheduler scheduler(2);
    std::atomic<int> counter{0};

    auto r1 = scheduler.schedule([&] { counter++; }, JobPriority::Critical);
    auto r2 = scheduler.schedule([&] { counter++; }, JobPriority::High);
    auto r3 = scheduler.schedule([&] { counter++; }, JobPriority::Normal);
    auto r4 = scheduler.schedule([&] { counter++; }, JobPriority::Low);

    ASSERT_TRUE(r1.is_ok());
    ASSERT_TRUE(r2.is_ok());
    ASSERT_TRUE(r3.is_ok());
    ASSERT_TRUE(r4.is_ok());

    scheduler.wait(r1.value());
    scheduler.wait(r2.value());
    scheduler.wait(r3.value());
    scheduler.wait(r4.value());

    EXPECT_EQ(counter.load(), 4);
}

TEST(GameJobSchedulerTest, PriorityOrderingExecutesHighBeforeLow) {
    GameJobScheduler scheduler(1);
    std::atomic<bool> blockerStarted{false};
    std::atomic<bool> releaseBlocker{false};

    auto blocker = scheduler.schedule(
        [&] {
            blockerStarted.store(true, std::memory_order_release);
            while (!releaseBlocker.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(1ms);
            }
        },
        JobPriority::Normal);
    ASSERT_TRUE(blocker.is_ok());

    while (!blockerStarted.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(1ms);
    }

    std::vector<int> executionOrder;
    std::mutex orderMutex;

    auto lowJob = scheduler.schedule(
        [&] {
            std::lock_guard lock(orderMutex);
            executionOrder.push_back(1);
        },
        JobPriority::Low);
    auto criticalJob = scheduler.schedule(
        [&] {
            std::lock_guard lock(orderMutex);
            executionOrder.push_back(2);
        },
        JobPriority::Critical);

    ASSERT_TRUE(lowJob.is_ok());
    ASSERT_TRUE(criticalJob.is_ok());

    releaseBlocker.store(true, std::memory_order_release);

    ASSERT_TRUE(scheduler.wait(blocker.value()).is_ok());
    ASSERT_TRUE(scheduler.wait(lowJob.value()).is_ok());
    ASSERT_TRUE(scheduler.wait(criticalJob.value()).is_ok());

    std::lock_guard lock(orderMutex);
    ASSERT_EQ(executionOrder.size(), 2u);
    EXPECT_EQ(executionOrder[0], 2);
    EXPECT_EQ(executionOrder[1], 1);
}

// ---------------------------------------------------------------------------
// Dependency chaining
// ---------------------------------------------------------------------------

TEST(GameJobSchedulerTest, ScheduleAfterExecutesInOrder) {
    GameJobScheduler scheduler(2);
    std::vector<int> order;
    std::mutex orderMutex;

    auto first = scheduler.schedule([&] {
        std::this_thread::sleep_for(10ms);
        std::lock_guard lock(orderMutex);
        order.push_back(1);
    });
    ASSERT_TRUE(first.is_ok());

    auto second = scheduler.scheduleAfter(first.value(), [&] {
        std::lock_guard lock(orderMutex);
        order.push_back(2);
    });
    ASSERT_TRUE(second.is_ok());

    scheduler.wait(second.value());

    std::lock_guard lock(orderMutex);
    ASSERT_EQ(order.size(), 2u);
    EXPECT_EQ(order[0], 1);
    EXPECT_EQ(order[1], 2);
}

TEST(GameJobSchedulerTest, ChainOfThreeDependentJobs) {
    GameJobScheduler scheduler(2);
    std::vector<int> order;
    std::mutex orderMutex;

    auto j1 = scheduler.schedule([&] {
        std::lock_guard lock(orderMutex);
        order.push_back(1);
    });
    ASSERT_TRUE(j1.is_ok());

    auto j2 = scheduler.scheduleAfter(j1.value(), [&] {
        std::lock_guard lock(orderMutex);
        order.push_back(2);
    });
    ASSERT_TRUE(j2.is_ok());

    auto j3 = scheduler.scheduleAfter(j2.value(), [&] {
        std::lock_guard lock(orderMutex);
        order.push_back(3);
    });
    ASSERT_TRUE(j3.is_ok());

    scheduler.wait(j3.value());

    std::lock_guard lock(orderMutex);
    ASSERT_EQ(order.size(), 3u);
    EXPECT_EQ(order[0], 1);
    EXPECT_EQ(order[1], 2);
    EXPECT_EQ(order[2], 3);
}

TEST(GameJobSchedulerTest, ScheduleAfterInvalidDependencyReturnsError) {
    GameJobScheduler scheduler(2);
    auto result = scheduler.scheduleAfter(9999, [] {});
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::JobNotFound);
}

// ---------------------------------------------------------------------------
// Tick scheduling
// ---------------------------------------------------------------------------

TEST(GameJobSchedulerTest, TickJobFiresAtInterval) {
    GameJobScheduler scheduler(2);
    std::atomic<int> ticks{0};

    auto result = scheduler.scheduleTick(50ms, [&] { ticks.fetch_add(1); });
    ASSERT_TRUE(result.is_ok());

    // Simulate 3 ticks at 50ms intervals: total 150ms
    scheduler.processTick(50ms);
    scheduler.processTick(50ms);
    scheduler.processTick(50ms);

    // Allow dispatched jobs to complete
    std::this_thread::sleep_for(100ms);

    EXPECT_GE(ticks.load(), 3);
}

TEST(GameJobSchedulerTest, ProcessTickNoDueJobsDoesNothing) {
    GameJobScheduler scheduler(2);
    std::atomic<int> ticks{0};

    scheduler.scheduleTick(100ms, [&] { ticks.fetch_add(1); });

    // Advance 30ms — not enough for 100ms interval
    scheduler.processTick(30ms);
    std::this_thread::sleep_for(50ms);

    EXPECT_EQ(ticks.load(), 0);
}

TEST(GameJobSchedulerTest, MultipleTickJobsDifferentIntervals) {
    GameJobScheduler scheduler(2);
    std::atomic<int> fastTicks{0};
    std::atomic<int> slowTicks{0};

    scheduler.scheduleTick(20ms, [&] { fastTicks.fetch_add(1); });
    scheduler.scheduleTick(50ms, [&] { slowTicks.fetch_add(1); });

    // Advance 60ms in 20ms steps
    scheduler.processTick(20ms);
    scheduler.processTick(20ms);
    scheduler.processTick(20ms);

    std::this_thread::sleep_for(100ms);

    EXPECT_GE(fastTicks.load(), 3);
    EXPECT_GE(slowTicks.load(), 1);
}

// ---------------------------------------------------------------------------
// Job control: wait
// ---------------------------------------------------------------------------

TEST(GameJobSchedulerTest, WaitBlocksUntilCompletion) {
    GameJobScheduler scheduler(2);
    std::atomic<bool> done{false};

    auto result = scheduler.schedule([&] {
        std::this_thread::sleep_for(50ms);
        done.store(true);
    });
    ASSERT_TRUE(result.is_ok());

    auto waitResult = scheduler.wait(result.value());
    EXPECT_TRUE(waitResult.is_ok());
    EXPECT_TRUE(done.load());
}

TEST(GameJobSchedulerTest, WaitNonExistentJobReturnsError) {
    GameJobScheduler scheduler(2);
    auto result = scheduler.wait(99999);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::JobNotFound);
}

// ---------------------------------------------------------------------------
// Job control: cancel
// ---------------------------------------------------------------------------

TEST(GameJobSchedulerTest, CancelPreventsExecution) {
    GameJobScheduler scheduler(1);
    std::atomic<bool> barrier{false};
    std::atomic<bool> targetExecuted{false};

    // Block the single worker with a long job
    auto blocker = scheduler.schedule([&] {
        while (!barrier.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(1ms);
        }
    });
    ASSERT_TRUE(blocker.is_ok());

    // Schedule target while worker is blocked
    auto target = scheduler.schedule([&] { targetExecuted.store(true); });
    ASSERT_TRUE(target.is_ok());

    // Cancel the pending target
    auto cancelResult = scheduler.cancel(target.value());
    EXPECT_TRUE(cancelResult.is_ok());

    // Release blocker
    barrier.store(true, std::memory_order_release);
    scheduler.wait(blocker.value());

    // Wait a bit for target to potentially execute
    scheduler.wait(target.value());

    EXPECT_FALSE(targetExecuted.load());
}

TEST(GameJobSchedulerTest, CancelCompletedJobReturnsError) {
    GameJobScheduler scheduler(2);

    auto result = scheduler.schedule([] {});
    ASSERT_TRUE(result.is_ok());
    scheduler.wait(result.value());

    auto cancelResult = scheduler.cancel(result.value());
    ASSERT_TRUE(cancelResult.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(cancelResult.error()), ErrorCode::JobCancelled);
}

TEST(GameJobSchedulerTest, CancelNonExistentJobReturnsError) {
    GameJobScheduler scheduler(2);
    auto result = scheduler.cancel(99999);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::JobNotFound);
}

TEST(GameJobSchedulerTest, CancelTickJob) {
    GameJobScheduler scheduler(2);
    std::atomic<int> ticks{0};

    auto result = scheduler.scheduleTick(20ms, [&] { ticks.fetch_add(1); });
    ASSERT_TRUE(result.is_ok());

    auto cancelResult = scheduler.cancel(result.value());
    EXPECT_TRUE(cancelResult.is_ok());

    // Process ticks — cancelled tick should not fire
    scheduler.processTick(20ms);
    scheduler.processTick(20ms);
    std::this_thread::sleep_for(50ms);

    EXPECT_EQ(ticks.load(), 0);
}

// ---------------------------------------------------------------------------
// Error handling
// ---------------------------------------------------------------------------

TEST(GameJobSchedulerTest, ErrorCodesAreInThreadSubsystem) {
    auto err = makeError(ErrorCode::JobScheduleFailed, "test");
    EXPECT_EQ(err.module, "Thread");
}

TEST(GameJobSchedulerTest, ScheduleAfterReturnsCorrectErrorCode) {
    GameJobScheduler scheduler(2);
    auto result = scheduler.scheduleAfter(0, [] {});
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::JobNotFound);
    EXPECT_EQ(result.error().module, "Thread");
}

// ---------------------------------------------------------------------------
// Bounded completed-job metadata lifecycle
// ---------------------------------------------------------------------------

TEST(GameJobSchedulerTest, WaitEvictsCompletedJobMetadata) {
    GameJobScheduler scheduler(2);
    auto job = scheduler.schedule([] {});
    ASSERT_TRUE(job.is_ok());
    ASSERT_TRUE(scheduler.wait(job.value()).is_ok());

    EXPECT_EQ(scheduler.trackedJobCount(), 0u);
    // Immediate cancel after wait still preserves JobCancelled semantics.
    auto cancelRes = scheduler.cancel(job.value());
    ASSERT_TRUE(cancelRes.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(cancelRes.error()), ErrorCode::JobCancelled);
}

TEST(GameJobSchedulerTest, BoundedMetadataAcross100kJobs) {
    constexpr std::size_t kRetentionCap = 4096;
    constexpr int kFireAndForgetJobs = 90000;
    constexpr int kAwaitedRounds = 10;
    constexpr int kAwaitedPerRound = 1000;  // <= kRetentionCap so every ID remains awaitable

    GameJobScheduler scheduler(4, kRetentionCap);
    EXPECT_EQ(scheduler.maxRetainedCompletedJobs(), kRetentionCap);

    std::atomic<int> executed{0};

    // 1. Awaited rounds verify wait() cleans metadata maps completely.
    for (int round = 0; round < kAwaitedRounds; ++round) {
        std::vector<GameJobScheduler::JobId> awaitedIds;
        awaitedIds.reserve(kAwaitedPerRound);
        for (int i = 0; i < kAwaitedPerRound; ++i) {
            auto res = scheduler.schedule([&] { executed.fetch_add(1, std::memory_order_relaxed); });
            ASSERT_TRUE(res.is_ok());
            awaitedIds.push_back(res.value());
        }
        for (auto id : awaitedIds) {
            ASSERT_TRUE(scheduler.wait(id).is_ok());
        }
        EXPECT_EQ(scheduler.trackedJobCount(), 0u);
    }

    // 2. Fire-and-forget jobs that are never awaited stay bounded by kRetentionCap.
    for (int i = 0; i < kFireAndForgetJobs; ++i) {
        auto res = scheduler.schedule([&] { executed.fetch_add(1, std::memory_order_relaxed); });
        ASSERT_TRUE(res.is_ok());
    }

    // Wait briefly for remaining fire-and-forget jobs to settle.
    const int totalExpected = kFireAndForgetJobs + (kAwaitedRounds * kAwaitedPerRound);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (executed.load(std::memory_order_relaxed) < totalExpected &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }

    EXPECT_EQ(executed.load(std::memory_order_relaxed), totalExpected);
    EXPECT_LE(scheduler.trackedJobCount(), kRetentionCap);
}
