/// @file job_scheduler.cpp
/// @brief GameJobScheduler implementation backed by kcenon::thread::typed_thread_pool
///        and kcenon::thread::cancellation_token.

#include "cgs/foundation/job_scheduler.hpp"

#include <atomic>
#include <future>
#include <kcenon/thread/core/cancellation_token.h>
#include <kcenon/thread/impl/typed_pool/callback_typed_job.h>
#include <kcenon/thread/typed_thread_pool.h>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace cgs::foundation {

// ---------------------------------------------------------------------------
// Priority mapping: CGS -> kcenon::thread::job_types
// ---------------------------------------------------------------------------
static kcenon::thread::job_types mapJobType(JobPriority p) noexcept {
    switch (p) {
        case JobPriority::Critical:
        case JobPriority::High:
            return kcenon::thread::job_types::RealTime;
        case JobPriority::Normal:
            return kcenon::thread::job_types::Batch;
        case JobPriority::Low:
            return kcenon::thread::job_types::Background;
    }
    return kcenon::thread::job_types::Batch;
}

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct GameJobScheduler::Impl {
    struct TickEntry {
        JobId id;
        std::chrono::milliseconds interval;
        std::chrono::milliseconds elapsed{0};
        JobFunc func;
        bool enabled{true};
    };

    struct JobState {
        std::mutex mtx;
        bool completed{false};
        std::vector<std::function<void()>> continuations;
    };

    static void markCompleted(const std::shared_ptr<JobState>& state) {
        std::vector<std::function<void()>> next;
        {
            std::lock_guard lock(state->mtx);
            state->completed = true;
            next.swap(state->continuations);
        }
        for (auto& fn : next) {
            if (fn) {
                fn();
            }
        }
    }

    std::shared_ptr<kcenon::thread::typed_thread_pool> pool;
    std::atomic<uint64_t> nextJobId{1};

    std::unordered_map<JobId, std::shared_future<void>> futures;
    std::unordered_map<JobId, kcenon::thread::cancellation_token> cancelTokens;
    std::unordered_map<JobId, std::shared_ptr<JobState>> states;

    std::vector<TickEntry> tickJobs;

    std::mutex mutex;
};

// ---------------------------------------------------------------------------
// Construction / Destruction / Move
// ---------------------------------------------------------------------------
GameJobScheduler::GameJobScheduler(std::size_t numThreads) : impl_(std::make_unique<Impl>()) {
    const std::size_t workerCount = (numThreads == 0) ? 1 : numThreads;
    impl_->pool = std::make_shared<kcenon::thread::typed_thread_pool>("GameJobScheduler");

    std::vector<std::unique_ptr<kcenon::thread::typed_thread_worker>> workers;
    workers.reserve(workerCount);
    for (std::size_t i = 0; i < workerCount; ++i) {
        auto worker = std::make_unique<kcenon::thread::typed_thread_worker>(
            kcenon::thread::get_all_job_types(), true);
        // typed_thread_pool::enqueue does not signal thread_base's condition variable,
        // so set a 1ms wake interval; wait_for checks work/stop predicates immediately.
        worker->set_wake_interval(std::chrono::milliseconds{1});
        workers.push_back(std::move(worker));
    }
    (void)impl_->pool->enqueue_batch(std::move(workers));
    (void)impl_->pool->start();
    impl_->pool->enable_priority_aging();
}

GameJobScheduler::~GameJobScheduler() {
    if (impl_ && impl_->pool) {
        impl_->pool->disable_priority_aging();
        (void)impl_->pool->stop(false);
    }
}

GameJobScheduler::GameJobScheduler(GameJobScheduler&&) noexcept = default;
GameJobScheduler& GameJobScheduler::operator=(GameJobScheduler&&) noexcept = default;

// ---------------------------------------------------------------------------
// schedule()
// ---------------------------------------------------------------------------
GameResult<GameJobScheduler::JobId> GameJobScheduler::schedule(JobFunc job, JobPriority priority) {
    auto id = impl_->nextJobId.fetch_add(1, std::memory_order_relaxed);
    auto token = kcenon::thread::cancellation_token::create();
    auto promise = std::make_shared<std::promise<void>>();
    auto future = promise->get_future().share();
    auto state = std::make_shared<Impl::JobState>();
    auto sharedFn = std::make_shared<JobFunc>(std::move(job));

    {
        std::lock_guard lock(impl_->mutex);
        impl_->futures[id] = future;
        impl_->cancelTokens[id] = token;
        impl_->states[id] = state;
    }

    auto typedJob = std::make_unique<kcenon::thread::callback_typed_job>(
        [sharedFn, token, promise, state]() -> kcenon::common::VoidResult {
            try {
                if (!token.is_cancelled() && sharedFn && *sharedFn) {
                    (*sharedFn)();
                }
                promise->set_value();
            } catch (...) {
                try {
                    promise->set_exception(std::current_exception());
                } catch (...) {
                    // Promise already satisfied.
                }
            }
            Impl::markCompleted(state);
            return kcenon::common::ok();
        },
        mapJobType(priority),
        "cgs_job_" + std::to_string(id));

    auto enqResult = impl_->pool->enqueue(std::move(typedJob));
    if (enqResult.is_err()) {
        std::lock_guard lock(impl_->mutex);
        impl_->futures.erase(id);
        impl_->cancelTokens.erase(id);
        impl_->states.erase(id);
        return GameResult<JobId>::err(makeError(
            ErrorCode::JobScheduleFailed, "failed to enqueue job: " + enqResult.error().message));
    }

    return GameResult<JobId>::ok(id);
}

// ---------------------------------------------------------------------------
// scheduleAfter()
// ---------------------------------------------------------------------------
GameResult<GameJobScheduler::JobId> GameJobScheduler::scheduleAfter(JobId dependency, JobFunc job) {
    std::shared_ptr<Impl::JobState> depState;
    JobId id = 0;
    auto token = kcenon::thread::cancellation_token::create();
    auto promise = std::make_shared<std::promise<void>>();
    auto future = promise->get_future().share();
    auto state = std::make_shared<Impl::JobState>();
    auto sharedFn = std::make_shared<JobFunc>(std::move(job));

    {
        std::lock_guard lock(impl_->mutex);
        auto it = impl_->states.find(dependency);
        if (it == impl_->states.end()) {
            return GameResult<JobId>::err(
                makeError(ErrorCode::JobNotFound, "dependency job not found"));
        }
        depState = it->second;

        id = impl_->nextJobId.fetch_add(1, std::memory_order_relaxed);
        impl_->futures[id] = future;
        impl_->cancelTokens[id] = token;
        impl_->states[id] = state;
    }

    auto enqueueDependent = [pool = impl_->pool, id, sharedFn, token, promise, state]() {
        auto typedJob = std::make_unique<kcenon::thread::callback_typed_job>(
            [sharedFn, token, promise, state]() -> kcenon::common::VoidResult {
                try {
                    if (!token.is_cancelled() && sharedFn && *sharedFn) {
                        (*sharedFn)();
                    }
                    promise->set_value();
                } catch (...) {
                    try {
                        promise->set_exception(std::current_exception());
                    } catch (...) {
                        // Promise already satisfied.
                    }
                }
                Impl::markCompleted(state);
                return kcenon::common::ok();
            },
            mapJobType(JobPriority::Normal),
            "cgs_job_" + std::to_string(id));

        auto enqResult = pool->enqueue(std::move(typedJob));
        if (enqResult.is_err()) {
            try {
                promise->set_exception(
                    std::make_exception_ptr(std::runtime_error(enqResult.error().message)));
            } catch (...) {
                // Promise already satisfied.
            }
            Impl::markCompleted(state);
        }
    };

    bool alreadyCompleted = false;
    {
        std::lock_guard lock(depState->mtx);
        if (depState->completed) {
            alreadyCompleted = true;
        } else {
            depState->continuations.push_back(std::move(enqueueDependent));
        }
    }

    if (alreadyCompleted) {
        enqueueDependent();
    }

    return GameResult<JobId>::ok(id);
}

// ---------------------------------------------------------------------------
// scheduleTick()
// ---------------------------------------------------------------------------
GameResult<GameJobScheduler::JobId> GameJobScheduler::scheduleTick(
    std::chrono::milliseconds interval, JobFunc job) {
    auto id = impl_->nextJobId.fetch_add(1, std::memory_order_relaxed);

    std::lock_guard lock(impl_->mutex);
    impl_->tickJobs.push_back(
        Impl::TickEntry{id, interval, std::chrono::milliseconds{0}, std::move(job), true});

    return GameResult<JobId>::ok(id);
}

// ---------------------------------------------------------------------------
// processTick()
// ---------------------------------------------------------------------------
void GameJobScheduler::processTick(std::chrono::milliseconds deltaTime) {
    std::vector<std::pair<JobId, JobFunc>> dueJobs;
    {
        std::lock_guard lock(impl_->mutex);
        for (auto& tick : impl_->tickJobs) {
            if (!tick.enabled) {
                continue;
            }
            tick.elapsed += deltaTime;
            if (tick.elapsed >= tick.interval) {
                tick.elapsed = std::chrono::milliseconds{0};
                dueJobs.emplace_back(tick.id, tick.func);
            }
        }
    }

    for (auto& [tickId, fn] : dueJobs) {
        auto sharedFn = std::make_shared<JobFunc>(std::move(fn));
        auto typedJob = std::make_unique<kcenon::thread::callback_typed_job>(
            [sharedFn]() -> kcenon::common::VoidResult {
                if (sharedFn && *sharedFn) {
                    (*sharedFn)();
                }
                return kcenon::common::ok();
            },
            kcenon::thread::job_types::RealTime,
            "cgs_tick_" + std::to_string(tickId));
        (void)impl_->pool->enqueue(std::move(typedJob));
    }
}

// ---------------------------------------------------------------------------
// wait()
// ---------------------------------------------------------------------------
GameResult<void> GameJobScheduler::wait(JobId id) {
    std::shared_future<void> future;
    {
        std::lock_guard lock(impl_->mutex);
        auto it = impl_->futures.find(id);
        if (it == impl_->futures.end()) {
            return GameResult<void>::err(makeError(ErrorCode::JobNotFound, "job not found"));
        }
        future = it->second;
    }

    try {
        future.get();
    } catch (...) {
        return GameResult<void>::err(makeError(ErrorCode::ThreadError, "job execution failed"));
    }

    return GameResult<void>::ok(std::monostate{});
}

// ---------------------------------------------------------------------------
// cancel()
// ---------------------------------------------------------------------------
GameResult<void> GameJobScheduler::cancel(JobId id) {
    std::lock_guard lock(impl_->mutex);

    auto tokenIt = impl_->cancelTokens.find(id);
    if (tokenIt == impl_->cancelTokens.end()) {
        for (auto& tick : impl_->tickJobs) {
            if (tick.id == id) {
                tick.enabled = false;
                return GameResult<void>::ok(std::monostate{});
            }
        }
        return GameResult<void>::err(makeError(ErrorCode::JobNotFound, "job not found"));
    }

    auto futIt = impl_->futures.find(id);
    if (futIt != impl_->futures.end()) {
        auto status = futIt->second.wait_for(std::chrono::seconds(0));
        if (status == std::future_status::ready) {
            return GameResult<void>::err(
                makeError(ErrorCode::JobCancelled, "job already completed"));
        }
    }

    tokenIt->second.cancel();
    return GameResult<void>::ok(std::monostate{});
}

}  // namespace cgs::foundation
