/// @file token_blacklist.cpp
/// @brief InMemoryTokenBlacklist and DatabaseTokenBlacklist implementations.
///
/// @see SRS-NFR-014

#include "cgs/service/token_blacklist.hpp"

#include "cgs/foundation/error_code.hpp"

#include <algorithm>
#include <cstdint>
#include <variant>

namespace cgs::service {

namespace {

using cgs::foundation::DbRow;
using cgs::foundation::ErrorCode;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;
using cgs::foundation::PreparedStatement;

std::int64_t toMicros(std::chrono::system_clock::time_point tp) noexcept {
    return static_cast<std::int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(tp.time_since_epoch()).count());
}

std::chrono::system_clock::time_point fromMicros(std::int64_t us) noexcept {
    return std::chrono::system_clock::time_point{std::chrono::microseconds{us}};
}

std::int64_t extractInt64(const DbRow& row, const std::string& key, std::int64_t fallback = 0) {
    auto it = row.find(key);
    if (it == row.end()) {
        return fallback;
    }
    if (const auto* i = std::get_if<std::int64_t>(&it->second)) {
        return *i;
    }
    if (const auto* s = std::get_if<std::string>(&it->second)) {
        try {
            return std::stoll(*s);
        } catch (...) {
            return fallback;
        }
    }
    if (const auto* b = std::get_if<bool>(&it->second)) {
        return *b ? 1 : 0;
    }
    return fallback;
}

}  // namespace

// ---------------------------------------------------------------------------
// InMemoryTokenBlacklist
// ---------------------------------------------------------------------------

InMemoryTokenBlacklist::InMemoryTokenBlacklist(std::chrono::seconds cleanupInterval)
    : cleanupInterval_(cleanupInterval), lastCleanup_(std::chrono::system_clock::now()) {}

void InMemoryTokenBlacklist::revoke(std::string_view jti,
                                    std::chrono::system_clock::time_point expiresAt) {
    std::unique_lock lock(mutex_);
    entries_.emplace(std::string(jti), expiresAt);

    // Periodic auto-cleanup: remove expired entries when interval has elapsed.
    auto now = std::chrono::system_clock::now();
    if (now - lastCleanup_ >= cleanupInterval_) {
        lastCleanup_ = now;
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->second <= now) {
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
    }
}

bool InMemoryTokenBlacklist::isRevoked(std::string_view jti) const {
    std::shared_lock lock(mutex_);
    return entries_.find(std::string(jti)) != entries_.end();
}

std::size_t InMemoryTokenBlacklist::cleanup() {
    std::unique_lock lock(mutex_);
    auto now = std::chrono::system_clock::now();
    lastCleanup_ = now;

    std::size_t removed = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->second <= now) {
            it = entries_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

std::size_t InMemoryTokenBlacklist::size() const {
    std::shared_lock lock(mutex_);
    return entries_.size();
}

// ---------------------------------------------------------------------------
// DatabaseTokenBlacklist
// ---------------------------------------------------------------------------

DatabaseTokenBlacklist::DatabaseTokenBlacklist(std::shared_ptr<cgs::foundation::GameDatabase> db,
                                               std::chrono::seconds cacheTtl,
                                               std::size_t maxCacheEntries)
    : db_(std::move(db)),
      cacheTtl_(std::max(std::chrono::seconds{0}, cacheTtl)),
      maxCacheEntries_(maxCacheEntries) {}

GameResult<void> DatabaseTokenBlacklist::initializeSchema() {
    if (!db_ || !db_->isConnected()) {
        return GameResult<void>::err(
            makeError(ErrorCode::NotConnected, "database is not connected"));
    }

    auto tableRes = db_->execute(
        "CREATE TABLE IF NOT EXISTS cgs_revoked_tokens ("
        "jti TEXT PRIMARY KEY, "
        "expires_at BIGINT NOT NULL"
        ")");
    if (tableRes.is_err()) {
        return GameResult<void>::err(tableRes.error());
    }

    auto idxRes = db_->execute(
        "CREATE INDEX IF NOT EXISTS idx_cgs_revoked_tokens_expires_at "
        "ON cgs_revoked_tokens(expires_at)");
    if (idxRes.is_err()) {
        return GameResult<void>::err(idxRes.error());
    }

    return GameResult<void>::ok(std::monostate{});
}

void DatabaseTokenBlacklist::revoke(std::string_view jti,
                                    std::chrono::system_clock::time_point expiresAt) {
    if (jti.empty() || !db_ || !db_->isConnected()) {
        return;
    }

    PreparedStatement stmt(
        "INSERT INTO cgs_revoked_tokens (jti, expires_at) "
        "VALUES ($jti, $expires_at) "
        "ON CONFLICT(jti) DO UPDATE SET expires_at = EXCLUDED.expires_at");
    stmt.bindString("jti", std::string(jti)).bindInt("expires_at", toMicros(expiresAt));
    (void)db_->executeCommand(stmt);

    cachePositiveHit(jti, std::chrono::system_clock::now(), expiresAt);
}

bool DatabaseTokenBlacklist::isRevoked(std::string_view jti) const {
    if (jti.empty()) {
        return false;
    }

    const auto now = std::chrono::system_clock::now();
    {
        std::shared_lock lock(cacheMutex_);
        if (auto it = positiveCache_.find(std::string(jti)); it != positiveCache_.end()) {
            if (it->second.cachedUntil > now && it->second.tokenExpiresAt > now) {
                return true;
            }
        }
    }

    if (!db_ || !db_->isConnected()) {
        return false;
    }

    PreparedStatement stmt(
        "SELECT expires_at FROM cgs_revoked_tokens "
        "WHERE jti = $jti AND expires_at > $now_us");
    stmt.bindString("jti", std::string(jti)).bindInt("now_us", toMicros(now));

    auto res = db_->query(stmt);
    if (res.is_err() || res.value().empty()) {
        return false;
    }

    const auto expiresAtUs = extractInt64(res.value().front(), "expires_at", toMicros(now));
    cachePositiveHit(jti, now, fromMicros(expiresAtUs));
    return true;
}

std::size_t DatabaseTokenBlacklist::cleanup() {
    const auto now = std::chrono::system_clock::now();
    {
        std::unique_lock lock(cacheMutex_);
        for (auto it = positiveCache_.begin(); it != positiveCache_.end();) {
            if (it->second.cachedUntil <= now || it->second.tokenExpiresAt <= now) {
                cacheOrder_.erase(it->second.orderIt);
                it = positiveCache_.erase(it);
            } else {
                ++it;
            }
        }
    }

    if (!db_ || !db_->isConnected()) {
        return 0;
    }

    const auto nowUs = toMicros(now);
    PreparedStatement deleteReturningStmt(
        "DELETE FROM cgs_revoked_tokens WHERE expires_at <= $now_us RETURNING jti");
    deleteReturningStmt.bindInt("now_us", nowUs);

    auto returningRes = db_->query(deleteReturningStmt);
    if (returningRes.is_ok()) {
        return returningRes.value().size();
    }

    PreparedStatement countStmt(
        "SELECT COUNT(*) AS cnt FROM cgs_revoked_tokens WHERE expires_at <= $now_us");
    countStmt.bindInt("now_us", nowUs);
    std::size_t expiredCount = 0;
    if (auto countRes = db_->query(countStmt); countRes.is_ok() && !countRes.value().empty()) {
        expiredCount = static_cast<std::size_t>(
            std::max<std::int64_t>(0, extractInt64(countRes.value().front(), "cnt", 0)));
    }

    PreparedStatement deleteStmt("DELETE FROM cgs_revoked_tokens WHERE expires_at <= $now_us");
    deleteStmt.bindInt("now_us", nowUs);
    if (db_->executeCommand(deleteStmt).is_err()) {
        return 0;
    }
    return expiredCount;
}

std::size_t DatabaseTokenBlacklist::size() const {
    if (!db_ || !db_->isConnected()) {
        return 0;
    }

    const auto nowUs = toMicros(std::chrono::system_clock::now());
    PreparedStatement stmt(
        "SELECT COUNT(*) AS cnt FROM cgs_revoked_tokens WHERE expires_at > $now_us");
    stmt.bindInt("now_us", nowUs);

    auto res = db_->query(stmt);
    if (res.is_err() || res.value().empty()) {
        return 0;
    }
    return static_cast<std::size_t>(
        std::max<std::int64_t>(0, extractInt64(res.value().front(), "cnt", 0)));
}

void DatabaseTokenBlacklist::cachePositiveHit(
    std::string_view jti,
    std::chrono::system_clock::time_point now,
    std::chrono::system_clock::time_point tokenExpiresAt) const {
    if (maxCacheEntries_ == 0 || cacheTtl_ <= std::chrono::seconds{0} || tokenExpiresAt <= now) {
        return;
    }

    const auto cachedUntil = std::min(now + cacheTtl_, tokenExpiresAt);
    std::unique_lock lock(cacheMutex_);

    // Evict expired cache entries lazily on write.
    for (auto it = positiveCache_.begin(); it != positiveCache_.end();) {
        if (it->second.cachedUntil <= now || it->second.tokenExpiresAt <= now) {
            cacheOrder_.erase(it->second.orderIt);
            it = positiveCache_.erase(it);
        } else {
            ++it;
        }
    }

    const std::string key(jti);
    if (auto existing = positiveCache_.find(key); existing != positiveCache_.end()) {
        existing->second.tokenExpiresAt = tokenExpiresAt;
        existing->second.cachedUntil = cachedUntil;
        cacheOrder_.splice(cacheOrder_.end(), cacheOrder_, existing->second.orderIt);
        return;
    }

    while (positiveCache_.size() >= maxCacheEntries_ && !cacheOrder_.empty()) {
        const auto oldestKey = cacheOrder_.front();
        cacheOrder_.pop_front();
        positiveCache_.erase(oldestKey);
    }

    cacheOrder_.push_back(key);
    auto orderIt = std::prev(cacheOrder_.end());
    positiveCache_.emplace(key, CachedEntry{tokenExpiresAt, cachedUntil, orderIt});
}

}  // namespace cgs::service
