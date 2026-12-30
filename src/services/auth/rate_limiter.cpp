/// @file rate_limiter.cpp
/// @brief Sharded bounded RateLimiter backed by kcenon::thread::token_bucket.

#include "cgs/service/rate_limiter.hpp"

#include <algorithm>
#include <functional>
#include <kcenon/thread/core/token_bucket.h>

namespace cgs::service {

RateLimiter::RateLimiter(uint32_t maxAttempts,
                         std::chrono::seconds window,
                         std::size_t maxTrackedKeys)
    : maxAttempts_(maxAttempts),
      window_(window),
      maxTrackedKeys_(maxTrackedKeys == 0 ? 1 : maxTrackedKeys),
      activeShards_(std::min(kShardCount, maxTrackedKeys_)) {}

RateLimiter::~RateLimiter() = default;

std::size_t RateLimiter::shardIndexFor(const std::string& key) const noexcept {
    return std::hash<std::string>{}(key) % activeShards_;
}

std::size_t RateLimiter::shardCap(std::size_t idx) const noexcept {
    if (idx >= activeShards_) {
        return 0;
    }
    return (maxTrackedKeys_ / activeShards_) + (idx < (maxTrackedKeys_ % activeShards_) ? 1 : 0);
}

std::unique_ptr<kcenon::thread::token_bucket> RateLimiter::makeBucket() const {
    const std::size_t windowSec = static_cast<std::size_t>(std::max<int64_t>(1, window_.count()));
    const std::size_t rate =
        std::max<std::size_t>(1, static_cast<std::size_t>(maxAttempts_) / windowSec);
    return std::make_unique<kcenon::thread::token_bucket>(rate,
                                                          std::max<std::size_t>(1, maxAttempts_));
}

std::size_t RateLimiter::purgeExpiredInShardLocked(Shard& shard, TimePoint now) const {
    std::size_t removed = 0;
    while (!shard.lruOrder.empty()) {
        const auto& oldestKey = shard.lruOrder.back();
        auto it = shard.entries.find(oldestKey);
        if (it == shard.entries.end()) {
            shard.lruOrder.pop_back();
            continue;
        }
        if ((now - it->second.lastAccess) < window_) {
            break;
        }
        shard.entries.erase(it);
        shard.lruOrder.pop_back();
        ++removed;
    }
    return removed;
}

bool RateLimiter::allow(const std::string& key) {
    if (maxAttempts_ == 0) {
        return false;
    }

    const std::size_t idx = shardIndexFor(key);
    const std::size_t cap = shardCap(idx);
    Shard& shard = shards_[idx];
    const TimePoint now = std::chrono::steady_clock::now();

    std::lock_guard<std::mutex> lock(shard.mutex);

    auto it = shard.entries.find(key);
    if (it == shard.entries.end()) {
        (void)purgeExpiredInShardLocked(shard, now);
        while (shard.entries.size() >= cap && !shard.lruOrder.empty()) {
            const std::string victim = shard.lruOrder.back();
            shard.lruOrder.pop_back();
            shard.entries.erase(victim);
        }

        shard.lruOrder.push_front(key);
        KeyEntry entry;
        entry.bucket = makeBucket();
        entry.windowStart = now;
        entry.lastAccess = now;
        entry.usedInWindow = 0;
        entry.lruIt = shard.lruOrder.begin();
        it = shard.entries.emplace(key, std::move(entry)).first;
    } else {
        shard.lruOrder.splice(shard.lruOrder.begin(), shard.lruOrder, it->second.lruIt);
        it->second.lastAccess = now;
        if ((now - it->second.windowStart) >= window_) {
            it->second.bucket = makeBucket();
            it->second.windowStart = now;
            it->second.usedInWindow = 0;
        }
    }

    if (it->second.usedInWindow >= maxAttempts_) {
        return false;
    }
    if (!it->second.bucket || !it->second.bucket->try_acquire(1)) {
        return false;
    }
    ++it->second.usedInWindow;
    return true;
}

uint32_t RateLimiter::remaining(const std::string& key) const {
    const std::size_t idx = shardIndexFor(key);
    const Shard& shard = shards_[idx];
    const TimePoint now = std::chrono::steady_clock::now();

    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.entries.find(key);
    if (it == shard.entries.end()) {
        return maxAttempts_;
    }
    if ((now - it->second.windowStart) >= window_) {
        return maxAttempts_;
    }
    return (it->second.usedInWindow >= maxAttempts_) ? 0u
                                                     : (maxAttempts_ - it->second.usedInWindow);
}

void RateLimiter::reset(const std::string& key) {
    const std::size_t idx = shardIndexFor(key);
    Shard& shard = shards_[idx];
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.entries.find(key);
    if (it != shard.entries.end()) {
        shard.lruOrder.erase(it->second.lruIt);
        shard.entries.erase(it);
    }
}

std::size_t RateLimiter::trackedKeyCount() const {
    std::size_t total = 0;
    for (std::size_t i = 0; i < activeShards_; ++i) {
        std::lock_guard<std::mutex> lock(shards_[i].mutex);
        total += shards_[i].entries.size();
    }
    return total;
}

std::size_t RateLimiter::evictExpired() {
    const TimePoint now = std::chrono::steady_clock::now();
    std::size_t total = 0;
    for (std::size_t i = 0; i < activeShards_; ++i) {
        std::lock_guard<std::mutex> lock(shards_[i].mutex);
        total += purgeExpiredInShardLocked(shards_[i], now);
    }
    return total;
}

}  // namespace cgs::service
