/// @file job_scheduler.cpp
/// @brief GameJobScheduler implementation backed by kcenon::thread::typed_thread_pool
///        and kcenon::thread::cancellation_token.

#include "cgs/foundation/job_scheduler.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <future>
#include <kcenon/thread/core/cancellation_token.h>
#include <kcenon/thread/impl/typed_pool/callback_typed_job.h>
#include <kcenon/thread/typed_thread_pool.h>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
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
        std::atomic<std::size_t> pendingDependents{0};
        std::vector<std::function<void()>> continuations;
    };

    struct Metadata {
        std::size_t maxRetainedCompletedJobs{kDefaultMaxRetainedCompletedJobs};
        mutable std::mutex mutex;
        std::unordered_map<JobId, std::shared_future<void>> futures;
        std::unordered_map<JobId, kcenon::thread::cancellation_token> cancelTokens;
        std::unordered_map<JobId, std::shared_ptr<JobState>> states;
        std::deque<JobId> completedOrder;
        std::deque<JobId> recentlyCompletedOrder;
        std::unordered_set<JobId> recentlyCompletedSet;
    };

    static void recordRecentCompletionLocked(Metadata& meta, JobId id) {
        if (meta.maxRetainedCompletedJobs == 0) {
            return;
        }
        if (meta.recentlyCompletedSet.insert(id).second) {
            meta.recentlyCompletedOrder.push_back(id);
            while (meta.recentlyCompletedOrder.size() > meta.maxRetainedCompletedJobs) {
                auto evicted = meta.recentlyCompletedOrder.front();
                meta.recentlyCompletedOrder.pop_front();
                meta.recentlyCompletedSet.erase(evicted);
            }
        }
    }

    static void eraseJobLocked(Metadata& meta, JobId id) {
        meta.futures.erase(id);
        meta.cancelTokens.erase(id);
        meta.states.erase(id);
    }

    static void evictCompletedLocked(Metadata& meta) {
        std::size_t scanned = 0;
        const std::size_t total = meta.completedOrder.size();
        while (meta.completedOrder.size() > meta.maxRetainedCompletedJobs && scanned < total) {
            const JobId oldest = meta.completedOrder.front();
            meta.completedOrder.pop_front();
            ++scanned;

            auto stateIt = meta.states.find(oldest);
            if (stateIt == meta.states.end()) {
                continue;
            }
            if (stateIt->second &&
                stateIt->second->pendingDependents.load(std::memory_order_acquire) > 0) {
                // Keep dependency metadata until its continuation consumes it.
                meta.completedOrder.push_back(oldest);
                continue;
            }
            eraseJobLocked(meta, oldest);
            recordRecentCompletionLocked(meta, oldest);
        }
    }

    static void markCompleted(const std::shared_ptr<Metadata>& meta,
                              JobId id,
                              const std::shared_ptr<JobState>& state) {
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

        if (!meta) {
            return;
        }

        std::lock_guard lock(meta->mutex);
        if (meta->states.contains(id)) {
            meta->completedOrder.push_back(id);
            evictCompletedLocked(*meta);
        } else {
            recordRecentCompletionLocked(*meta, id);
        }
    }

    std::shared_ptr<kcenon::thread::typed_thread_pool> pool;
    std::shared_ptr<Metadata> meta{std::make_shared<Metadata>()};
    std::atomic<uint64_t> nextJobId{1};

    std::vector<TickEntry> tickJobs;
    mutable std::mutex tickMutex;
};

// ---------------------------------------------------------------------------
// Construction / Destruction / Move
// ---------------------------------------------------------------------------
GameJobScheduler::GameJobScheduler(std::size_t numThreads, std::size_t maxRetainedCompletedJobs)
    : impl_(std::make_unique<Impl>()) {
    impl_->meta->maxRetainedCompletedJobs = maxRetainedCompletedJobs;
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
    auto meta = impl_->meta;

    {
        std::lock_guard lock(meta->mutex);
        meta->futures[id] = future;
        meta->cancelTokens[id] = token;
        meta->states[id] = state;
    }

    auto typedJob = std::make_unique<kcenon::thread::callback_typed_job>(
        [meta, id, sharedFn, token, promise, state]() -> kcenon::common::VoidResult {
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
            Impl::markCompleted(meta, id, state);
            return kcenon::common::ok();
        },
        mapJobType(priority),
        "cgs_job_" + std::to_string(id));

    auto enqResult = impl_->pool->enqueue(std::move(typedJob));
    if (enqResult.is_err()) {
        std::lock_guard lock(meta->mutex);
        Impl::eraseJobLocked(*meta, id);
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
    auto meta = impl_->meta;

    {
        std::lock_guard lock(meta->mutex);
        auto it = meta->states.find(dependency);
        if (it == meta->states.end()) {
            return GameResult<JobId>::err(
                makeError(ErrorCode::JobNotFound, "dependency job not found"));
        }
        depState = it->second;
        depState->pendingDependents.fetch_add(1, std::memory_order_acq_rel);

        id = impl_->nextJobId.fetch_add(1, std::memory_order_relaxed);
        meta->futures[id] = future;
        meta->cancelTokens[id] = token;
        meta->states[id] = state;
    }

    auto enqueueDependent =
        [pool = impl_->pool, meta, id, sharedFn, token, promise, state, depState]() {
            depState->pendingDependents.fetch_sub(1, std::memory_order_acq_rel);
            auto typedJob = std::make_unique<kcenon::thread::callback_typed_job>(
                [meta, id, sharedFn, token, promise, state]() -> kcenon::common::VoidResult {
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
                    Impl::markCompleted(meta, id, state);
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
                Impl::markCompleted(meta, id, state);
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

    std::lock_guard lock(impl_->tickMutex);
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
        std::lock_guard lock(impl_->tickMutex);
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
    std::shared_ptr<Impl::JobState> state;
    auto meta = impl_->meta;
    {
        std::lock_guard lock(meta->mutex);
        auto it = meta->futures.find(id);
        if (it == meta->futures.end()) {
            if (meta->recentlyCompletedSet.contains(id)) {
                return GameResult<void>::ok(std::monostate{});
            }
            return GameResult<void>::err(makeError(ErrorCode::JobNotFound, "job not found"));
        }
        future = it->second;
        if (auto sit = meta->states.find(id); sit != meta->states.end()) {
            state = sit->second;
        }
    }

    try {
        future.get();
    } catch (...) {
        std::lock_guard lock(meta->mutex);
        if (!state || state->pendingDependents.load(std::memory_order_acquire) == 0) {
            Impl::eraseJobLocked(*meta, id);
            Impl::recordRecentCompletionLocked(*meta, id);
        }
        return GameResult<void>::err(makeError(ErrorCode::ThreadError, "job execution failed"));
    }

    {
        std::lock_guard lock(meta->mutex);
        if (!state || state->pendingDependents.load(std::memory_order_acquire) == 0) {
            Impl::eraseJobLocked(*meta, id);
            Impl::recordRecentCompletionLocked(*meta, id);
        }
    }

    return GameResult<void>::ok(std::monostate{});
}

// ---------------------------------------------------------------------------
// cancel()
// ---------------------------------------------------------------------------
GameResult<void> GameJobScheduler::cancel(JobId id) {
    auto meta = impl_->meta;
    {
        std::lock_guard lock(meta->mutex);

        auto tokenIt = meta->cancelTokens.find(id);
        if (tokenIt != meta->cancelTokens.end()) {
            auto futIt = meta->futures.find(id);
            if (futIt != meta->futures.end()) {
                auto status = futIt->second.wait_for(std::chrono::seconds(0));
                if (status == std::future_status::ready) {
                    return GameResult<void>::err(
                        makeError(ErrorCode::JobCancelled, "job already completed"));
                }
            }
            tokenIt->second.cancel();
            return GameResult<void>::ok(std::monostate{});
        }

        if (meta->recentlyCompletedSet.contains(id)) {
            return GameResult<void>::err(
                makeError(ErrorCode::JobCancelled, "job already completed"));
        }
    }

    std::lock_guard tickLock(impl_->tickMutex);
    for (auto& tick : impl_->tickJobs) {
        if (tick.id == id) {
            tick.enabled = false;
            return GameResult<void>::ok(std::monostate{});
        }
    }
    return GameResult<void>::err(makeError(ErrorCode::JobNotFound, "job not found"));
}

// ---------------------------------------------------------------------------
// Observability
// ---------------------------------------------------------------------------
std::size_t GameJobScheduler::trackedJobCount() const {
    std::lock_guard lock(impl_->meta->mutex);
    return std::max({impl_->meta->futures.size(),
                     impl_->meta->cancelTokens.size(),
                     impl_->meta->states.size()});
}

std::size_t GameJobScheduler::maxRetainedCompletedJobs() const noexcept {
    return impl_->meta->maxRetainedCompletedJobs;
}

}  // namespace cgs::foundation
