/// @file token_store.cpp
/// @brief InMemoryTokenStore and DatabaseTokenStore implementations.

#include "cgs/service/token_store.hpp"

#include "cgs/foundation/error_code.hpp"

#include <chrono>
#include <cstdint>
#include <string>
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

std::string extractString(const DbRow& row, const std::string& key) {
    auto it = row.find(key);
    if (it == row.end()) {
        return {};
    }
    if (const auto* s = std::get_if<std::string>(&it->second)) {
        return *s;
    }
    return {};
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
// InMemoryTokenStore
// ---------------------------------------------------------------------------

void InMemoryTokenStore::store(RefreshTokenRecord record) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto key = record.token;
    tokens_.emplace(std::move(key), std::move(record));
}

std::optional<RefreshTokenRecord> InMemoryTokenStore::find(std::string_view token) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tokens_.find(std::string(token));
    if (it == tokens_.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool InMemoryTokenStore::revoke(std::string_view token) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tokens_.find(std::string(token));
    if (it == tokens_.end()) {
        return false;
    }
    it->second.revoked = true;
    return true;
}

void InMemoryTokenStore::revokeAllForUser(uint64_t userId) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [key, record] : tokens_) {
        if (record.userId == userId) {
            record.revoked = true;
        }
    }
}

void InMemoryTokenStore::removeExpired() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto now = std::chrono::system_clock::now();
    for (auto it = tokens_.begin(); it != tokens_.end();) {
        if (it->second.expiresAt <= now || it->second.revoked) {
            it = tokens_.erase(it);
        } else {
            ++it;
        }
    }
}

// ---------------------------------------------------------------------------
// DatabaseTokenStore
// ---------------------------------------------------------------------------

DatabaseTokenStore::DatabaseTokenStore(std::shared_ptr<cgs::foundation::GameDatabase> db)
    : db_(std::move(db)) {}

GameResult<void> DatabaseTokenStore::initializeSchema() {
    if (!db_ || !db_->isConnected()) {
        return GameResult<void>::err(
            makeError(ErrorCode::NotConnected, "database is not connected"));
    }

    auto tableRes = db_->execute(
        "CREATE TABLE IF NOT EXISTS cgs_auth_refresh_tokens ("
        "token TEXT PRIMARY KEY, "
        "user_id BIGINT NOT NULL, "
        "expires_at_us BIGINT NOT NULL, "
        "revoked INTEGER NOT NULL DEFAULT 0"
        ")");
    if (tableRes.is_err()) {
        return GameResult<void>::err(tableRes.error());
    }

    auto idxRes = db_->execute(
        "CREATE INDEX IF NOT EXISTS idx_cgs_auth_refresh_tokens_user_id "
        "ON cgs_auth_refresh_tokens(user_id)");
    if (idxRes.is_err()) {
        return GameResult<void>::err(idxRes.error());
    }

    return GameResult<void>::ok(std::monostate{});
}

void DatabaseTokenStore::store(RefreshTokenRecord record) {
    if (!db_ || !db_->isConnected()) {
        return;
    }

    PreparedStatement stmt(
        "INSERT INTO cgs_auth_refresh_tokens (token, user_id, expires_at_us, revoked) "
        "VALUES ($token, $user_id, $expires_at_us, $revoked) "
        "ON CONFLICT(token) DO UPDATE SET "
        "user_id = EXCLUDED.user_id, "
        "expires_at_us = EXCLUDED.expires_at_us, "
        "revoked = EXCLUDED.revoked");
    stmt.bindString("token", std::move(record.token))
        .bindInt("user_id", static_cast<std::int64_t>(record.userId))
        .bindInt("expires_at_us", toMicros(record.expiresAt))
        .bindInt("revoked", record.revoked ? 1 : 0);

    (void)db_->executeCommand(stmt);
}

std::optional<RefreshTokenRecord> DatabaseTokenStore::find(std::string_view token) const {
    if (!db_ || !db_->isConnected()) {
        return std::nullopt;
    }

    PreparedStatement stmt(
        "SELECT token, user_id, expires_at_us, revoked "
        "FROM cgs_auth_refresh_tokens WHERE token = $token");
    stmt.bindString("token", std::string(token));

    auto res = db_->query(stmt);
    if (res.is_err() || res.value().empty()) {
        return std::nullopt;
    }

    const auto& row = res.value().front();
    RefreshTokenRecord record;
    record.token = extractString(row, "token");
    record.userId = static_cast<uint64_t>(extractInt64(row, "user_id", 0));
    record.expiresAt = fromMicros(extractInt64(row, "expires_at_us", 0));
    record.revoked = (extractInt64(row, "revoked", 0) != 0);
    return record;
}

bool DatabaseTokenStore::revoke(std::string_view token) {
    if (!db_ || !db_->isConnected()) {
        return false;
    }

    PreparedStatement stmt(
        "UPDATE cgs_auth_refresh_tokens SET revoked = 1 "
        "WHERE token = $token RETURNING token");
    stmt.bindString("token", std::string(token));

    auto res = db_->query(stmt);
    return res.is_ok() && !res.value().empty();
}

void DatabaseTokenStore::revokeAllForUser(uint64_t userId) {
    if (!db_ || !db_->isConnected()) {
        return;
    }

    PreparedStatement stmt(
        "UPDATE cgs_auth_refresh_tokens SET revoked = 1 WHERE user_id = $user_id");
    stmt.bindInt("user_id", static_cast<std::int64_t>(userId));

    (void)db_->executeCommand(stmt);
}

void DatabaseTokenStore::removeExpired() {
    if (!db_ || !db_->isConnected()) {
        return;
    }

    const auto nowUs = toMicros(std::chrono::system_clock::now());
    PreparedStatement stmt(
        "DELETE FROM cgs_auth_refresh_tokens "
        "WHERE expires_at_us <= $now_us OR revoked = 1");
    stmt.bindInt("now_us", nowUs);

    (void)db_->executeCommand(stmt);
}

}  // namespace cgs::service
