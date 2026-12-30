#pragma once

/// @file token_blacklist.hpp
/// @brief Access token blacklist interface, in-memory implementation, and
///        persistent SQL (PostgreSQL / SQLite) implementation backed by GameDatabase.
///
/// Maintains a set of revoked JWT IDs (jti) to prevent use of
/// compromised or logged-out access tokens before their natural expiry.
///
/// @see SRS-NFR-014

#include "cgs/foundation/game_database.hpp"
#include "cgs/foundation/game_result.hpp"

#include <chrono>
#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace cgs::service {

/// Abstract interface for access token blacklists keyed by JWT ID (jti).
///
/// Implementations must be thread-safe when shared across worker threads.
class ITokenBlacklist {
public:
    virtual ~ITokenBlacklist() = default;

    /// Add a revoked token ID until its natural expiry time.
    virtual void revoke(std::string_view jti, std::chrono::system_clock::time_point expiresAt) = 0;

    /// Check whether a token ID is currently blacklisted.
    [[nodiscard]] virtual bool isRevoked(std::string_view jti) const = 0;

    /// Remove entries whose expiry has passed. Returns number removed.
    virtual std::size_t cleanup() = 0;

    /// Number of active entries tracked in the blacklist.
    [[nodiscard]] virtual std::size_t size() const = 0;
};

/// In-memory access token blacklist keyed by JWT ID (jti).
///
/// Tokens are automatically removed after their expiry time,
/// preventing unbounded memory growth.
class InMemoryTokenBlacklist : public ITokenBlacklist {
public:
    /// Construct with the interval between automatic cleanup passes.
    explicit InMemoryTokenBlacklist(std::chrono::seconds cleanupInterval);

    /// Add a token to the blacklist.
    ///
    /// @param jti       The JWT ID claim value.
    /// @param expiresAt When the token naturally expires (for auto-cleanup).
    void revoke(std::string_view jti, std::chrono::system_clock::time_point expiresAt) override;

    /// Check if a token is blacklisted.
    [[nodiscard]] bool isRevoked(std::string_view jti) const override;

    /// Remove entries whose expiry has passed. Returns number removed.
    std::size_t cleanup() override;

    /// Number of entries currently in the blacklist.
    [[nodiscard]] std::size_t size() const override;

private:
    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, std::chrono::system_clock::time_point> entries_;
    std::chrono::seconds cleanupInterval_;
    std::chrono::system_clock::time_point lastCleanup_;
};

/// Backward-compatible alias for single-process deployments and tests.
using TokenBlacklist = InMemoryTokenBlacklist;

/// Persistent SQL access token blacklist backed by GameDatabase (PostgreSQL or SQLite).
///
/// Stores revoked JTIs in `cgs_revoked_tokens(jti, expires_at)` using wire-bound
/// prepared statements and fronts database queries with a bounded short-TTL
/// positive cache so repeated checks are fast while cross-pod revocation takes
/// effect immediately on cache miss.
class DatabaseTokenBlacklist : public ITokenBlacklist {
public:
    explicit DatabaseTokenBlacklist(std::shared_ptr<cgs::foundation::GameDatabase> db,
                                    std::chrono::seconds cacheTtl = std::chrono::seconds{2},
                                    std::size_t maxCacheEntries = 65536);

    /// Create the cgs_revoked_tokens table and expiry index if needed.
    [[nodiscard]] cgs::foundation::GameResult<void> initializeSchema();

    void revoke(std::string_view jti, std::chrono::system_clock::time_point expiresAt) override;

    [[nodiscard]] bool isRevoked(std::string_view jti) const override;

    std::size_t cleanup() override;

    [[nodiscard]] std::size_t size() const override;

private:
    struct CachedEntry {
        std::chrono::system_clock::time_point tokenExpiresAt{};
        std::chrono::system_clock::time_point cachedUntil{};
        std::list<std::string>::iterator orderIt;
    };

    void cachePositiveHit(std::string_view jti,
                          std::chrono::system_clock::time_point now,
                          std::chrono::system_clock::time_point tokenExpiresAt) const;

    std::shared_ptr<cgs::foundation::GameDatabase> db_;
    std::chrono::seconds cacheTtl_;
    std::size_t maxCacheEntries_;

    mutable std::shared_mutex cacheMutex_;
    mutable std::list<std::string> cacheOrder_;
    mutable std::unordered_map<std::string, CachedEntry> positiveCache_;
};

}  // namespace cgs::service
