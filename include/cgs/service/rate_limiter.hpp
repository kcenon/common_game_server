#pragma once

/// @file rate_limiter.hpp
/// @brief Sharded bounded rate limiter backed by kcenon::thread::token_bucket
///        with LRU/TTL idle-key eviction for login attempt throttling.
///
/// @see SRS-SVC-001 (rate limiting on login attempts)

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace kcenon::thread {
class token_bucket;
}  // namespace kcenon::thread

namespace cgs::service {

/// Hash-sharded, memory-bounded sliding-window + token-bucket rate limiter.
///
/// Uses kcenon::thread::token_bucket per tracked key with LRU + TTL eviction
/// so memory stays bounded under distributed brute-force attacks.
class RateLimiter {
public:
    static constexpr std::size_t kDefaultMaxTrackedKeys = 100000;
    static constexpr std::size_t kShardCount = 64;

    /// Construct with max attempts allowed per window duration and tracked-key cap.
    RateLimiter(uint32_t maxAttempts,
                std::chrono::seconds window,
                std::size_t maxTrackedKeys = kDefaultMaxTrackedKeys);
    ~RateLimiter();

    RateLimiter(const RateLimiter&) = delete;
    RateLimiter& operator=(const RateLimiter&) = delete;

    /// Record an attempt for the given key.
    /// Returns true if allowed, false if rate limit exceeded.
    [[nodiscard]] bool allow(const std::string& key);

    /// Get remaining attempts for the given key within the current window.
    [[nodiscard]] uint32_t remaining(const std::string& key) const;

    /// Reset all tracked attempts for the given key.
    void reset(const std::string& key);

    /// Return total tracked keys currently held across all shards.
    [[nodiscard]] std::size_t trackedKeyCount() const;

    /// Configured global limit of tracked keys across all shards.
    [[nodiscard]] std::size_t maxTrackedKeys() const noexcept;

    /// Manually purge expired idle keys across shards; returns number evicted.
    std::size_t evictExpired();

private:
    using TimePoint = std::chrono::steady_clock::time_point;

    struct KeyEntry {
        std::unique_ptr<kcenon::thread::token_bucket> bucket;
        TimePoint windowStart{};
        TimePoint lastAccess{};
        uint32_t usedInWindow = 0;
        std::list<std::string>::iterator lruIt;
    };

    struct Shard {
        mutable std::mutex mutex;
        std::list<std::string> lruOrder;
        std::unordered_map<std::string, KeyEntry> entries;
    };

    [[nodiscard]] std::size_t shardIndexFor(const std::string& key) const noexcept;
    [[nodiscard]] std::size_t shardCap(std::size_t idx) const noexcept;
    std::unique_ptr<kcenon::thread::token_bucket> makeBucket() const;
    std::size_t purgeExpiredInShardLocked(Shard& shard, TimePoint now) const;

    uint32_t maxAttempts_;
    std::chrono::seconds window_;
    std::size_t maxTrackedKeys_;
    std::size_t activeShards_;
    std::array<Shard, kShardCount> shards_;
};

}  // namespace cgs::service
