/// @file token_bucket.cpp
/// @brief Per-key TokenBucket delegating to lock-free kcenon::thread::token_bucket.

#include "cgs/service/token_bucket.hpp"

#include <kcenon/thread/core/token_bucket.h>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace cgs::service {

struct TokenBucket::Impl {
    uint32_t capacity;
    uint32_t refillRate;
    mutable std::shared_mutex mutex;
    std::unordered_map<std::string, std::unique_ptr<kcenon::thread::token_bucket>> buckets;

    Impl(uint32_t cap, uint32_t rate) : capacity(cap), refillRate(rate) {}

    kcenon::thread::token_bucket& getOrCreate(const std::string& key) {
        {
            std::shared_lock lock(mutex);
            auto it = buckets.find(key);
            if (it != buckets.end()) {
                return *it->second;
            }
        }
        std::unique_lock lock(mutex);
        auto [it, inserted] = buckets.try_emplace(key, nullptr);
        if (inserted || !it->second) {
            // NOTE: kcenon::thread::token_bucket takes (tokens_per_second, burst_size).
            it->second = std::make_unique<kcenon::thread::token_bucket>(
                static_cast<std::size_t>(refillRate), static_cast<std::size_t>(capacity));
        }
        return *it->second;
    }
};

TokenBucket::TokenBucket(uint32_t capacity, uint32_t refillRate)
    : impl_(std::make_unique<Impl>(capacity, refillRate)) {}

TokenBucket::~TokenBucket() = default;
TokenBucket::TokenBucket(TokenBucket&&) noexcept = default;
TokenBucket& TokenBucket::operator=(TokenBucket&&) noexcept = default;

bool TokenBucket::consume(const std::string& key) {
    return consume(key, 1);
}

bool TokenBucket::consume(const std::string& key, uint32_t tokens) {
    return impl_->getOrCreate(key).try_acquire(static_cast<std::size_t>(tokens));
}

uint32_t TokenBucket::available(const std::string& key) const {
    std::shared_lock lock(impl_->mutex);
    auto it = impl_->buckets.find(key);
    if (it == impl_->buckets.end() || !it->second) {
        return impl_->capacity;
    }
    return static_cast<uint32_t>(it->second->available_tokens());
}

void TokenBucket::remove(const std::string& key) {
    std::unique_lock lock(impl_->mutex);
    impl_->buckets.erase(key);
}

void TokenBucket::reset(const std::string& key) {
    std::unique_lock lock(impl_->mutex);
    auto it = impl_->buckets.find(key);
    if (it != impl_->buckets.end() && it->second) {
        it->second->reset();
    } else {
        impl_->buckets[key] = std::make_unique<kcenon::thread::token_bucket>(
            static_cast<std::size_t>(impl_->refillRate), static_cast<std::size_t>(impl_->capacity));
    }
}

}  // namespace cgs::service
