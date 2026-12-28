#pragma once

/// @file token_bucket.hpp
/// @brief Per-key token bucket rate limiter backed by lock-free
///        kcenon::thread::token_bucket.
///
/// @see SRS-SVC-002.5

#include <cstdint>
#include <memory>
#include <string>

namespace cgs::service {

/// Per-key token bucket rate limiter delegating token accounting and continuous
/// refill to kcenon::thread::token_bucket (lock-free CAS implementation).
class TokenBucket {
public:
    /// Construct with capacity (max burst) and refill rate (tokens/second).
    TokenBucket(uint32_t capacity, uint32_t refillRate);
    ~TokenBucket();

    TokenBucket(const TokenBucket&) = delete;
    TokenBucket& operator=(const TokenBucket&) = delete;
    TokenBucket(TokenBucket&&) noexcept;
    TokenBucket& operator=(TokenBucket&&) noexcept;

    /// Try to consume one token for the given key.
    [[nodiscard]] bool consume(const std::string& key);

    /// Try to consume N tokens for the given key.
    [[nodiscard]] bool consume(const std::string& key, uint32_t tokens);

    /// Get current available tokens for the given key.
    [[nodiscard]] uint32_t available(const std::string& key) const;

    /// Remove tracking for the given key (e.g., on disconnect).
    void remove(const std::string& key);

    /// Reset a key's bucket to full capacity.
    void reset(const std::string& key);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cgs::service
