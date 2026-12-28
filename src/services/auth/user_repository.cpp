/// @file user_repository.cpp
/// @brief InMemoryUserRepository and DatabaseUserRepository implementations.

#include "cgs/service/user_repository.hpp"

#include "cgs/foundation/error_code.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace cgs::service {

namespace {

using cgs::foundation::DatabaseType;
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

std::string serializeRoles(const std::vector<std::string>& roles) {
    std::string out = "[";
    for (std::size_t i = 0; i < roles.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        out.push_back('"');
        for (char c : roles[i]) {
            if (c == '\\' || c == '"') {
                out.push_back('\\');
            }
            out.push_back(c);
        }
        out.push_back('"');
    }
    out.push_back(']');
    return out;
}

std::vector<std::string> deserializeRoles(std::string_view encoded) {
    std::vector<std::string> roles;
    std::size_t i = 0;
    while (i < encoded.size()) {
        if (encoded[i] != '"') {
            ++i;
            continue;
        }
        ++i;  // skip opening quote
        std::string item;
        while (i < encoded.size() && encoded[i] != '"') {
            if (encoded[i] == '\\' && i + 1 < encoded.size()) {
                ++i;
            }
            item.push_back(encoded[i++]);
        }
        if (i < encoded.size() && encoded[i] == '"') {
            ++i;
        }
        roles.push_back(std::move(item));
    }
    return roles;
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

UserRecord rowToUserRecord(const DbRow& row) {
    UserRecord record;
    record.id = static_cast<uint64_t>(extractInt64(row, "id", 0));
    record.username = extractString(row, "username");
    record.email = extractString(row, "email");
    record.passwordHash = extractString(row, "password_hash");
    record.salt = extractString(row, "salt");
    const auto statusInt = extractInt64(row, "status", 0);
    if (statusInt == static_cast<std::int64_t>(UserStatus::Suspended)) {
        record.status = UserStatus::Suspended;
    } else if (statusInt == static_cast<std::int64_t>(UserStatus::Deleted)) {
        record.status = UserStatus::Deleted;
    } else {
        record.status = UserStatus::Active;
    }
    record.roles = deserializeRoles(extractString(row, "roles"));
    record.createdAt = fromMicros(extractInt64(row, "created_at_us", 0));
    record.updatedAt = fromMicros(extractInt64(row, "updated_at_us", 0));
    return record;
}

}  // namespace

// ---------------------------------------------------------------------------
// InMemoryUserRepository
// ---------------------------------------------------------------------------

std::optional<UserRecord> InMemoryUserRepository::findById(uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = users_.find(id);
    if (it == users_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<UserRecord> InMemoryUserRepository::findByUsername(std::string_view username) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [id, user] : users_) {
        if (user.username == username) {
            return user;
        }
    }
    return std::nullopt;
}

std::optional<UserRecord> InMemoryUserRepository::findByEmail(std::string_view email) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [id, user] : users_) {
        if (user.email == email) {
            return user;
        }
    }
    return std::nullopt;
}

uint64_t InMemoryUserRepository::create(UserRecord record) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto id = nextId_++;
    record.id = id;
    auto now = std::chrono::system_clock::now();
    record.createdAt = now;
    record.updatedAt = now;
    users_.emplace(id, std::move(record));
    return id;
}

bool InMemoryUserRepository::update(const UserRecord& record) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = users_.find(record.id);
    if (it == users_.end()) {
        return false;
    }
    it->second = record;
    it->second.updatedAt = std::chrono::system_clock::now();
    return true;
}

// ---------------------------------------------------------------------------
// DatabaseUserRepository
// ---------------------------------------------------------------------------

DatabaseUserRepository::DatabaseUserRepository(std::shared_ptr<cgs::foundation::GameDatabase> db)
    : db_(std::move(db)) {}

GameResult<void> DatabaseUserRepository::initializeSchema() {
    if (!db_ || !db_->isConnected()) {
        return GameResult<void>::err(
            makeError(ErrorCode::NotConnected, "database is not connected"));
    }

    const std::string idColumn = (db_->dbType() == DatabaseType::PostgreSQL)
                                     ? "id BIGSERIAL PRIMARY KEY"
                                     : "id INTEGER PRIMARY KEY AUTOINCREMENT";

    const std::string ddl = "CREATE TABLE IF NOT EXISTS cgs_auth_users (" + idColumn +
                            ", username TEXT NOT NULL UNIQUE"
                            ", email TEXT NOT NULL UNIQUE"
                            ", password_hash TEXT NOT NULL"
                            ", salt TEXT NOT NULL"
                            ", status INTEGER NOT NULL DEFAULT 0"
                            ", roles TEXT NOT NULL DEFAULT '[]'"
                            ", created_at_us BIGINT NOT NULL"
                            ", updated_at_us BIGINT NOT NULL"
                            ")";

    auto res = db_->execute(ddl);
    if (res.is_err()) {
        return GameResult<void>::err(res.error());
    }
    return GameResult<void>::ok(std::monostate{});
}

std::optional<UserRecord> DatabaseUserRepository::findById(uint64_t id) const {
    if (!db_ || !db_->isConnected()) {
        return std::nullopt;
    }

    PreparedStatement stmt(
        "SELECT id, username, email, password_hash, salt, status, roles, "
        "created_at_us, updated_at_us FROM cgs_auth_users WHERE id = $id");
    stmt.bindInt("id", static_cast<std::int64_t>(id));

    auto res = db_->query(stmt);
    if (res.is_err() || res.value().empty()) {
        return std::nullopt;
    }
    return rowToUserRecord(res.value().front());
}

std::optional<UserRecord> DatabaseUserRepository::findByUsername(std::string_view username) const {
    if (!db_ || !db_->isConnected()) {
        return std::nullopt;
    }

    PreparedStatement stmt(
        "SELECT id, username, email, password_hash, salt, status, roles, "
        "created_at_us, updated_at_us FROM cgs_auth_users WHERE username = $username");
    stmt.bindString("username", std::string(username));

    auto res = db_->query(stmt);
    if (res.is_err() || res.value().empty()) {
        return std::nullopt;
    }
    return rowToUserRecord(res.value().front());
}

std::optional<UserRecord> DatabaseUserRepository::findByEmail(std::string_view email) const {
    if (!db_ || !db_->isConnected()) {
        return std::nullopt;
    }

    PreparedStatement stmt(
        "SELECT id, username, email, password_hash, salt, status, roles, "
        "created_at_us, updated_at_us FROM cgs_auth_users WHERE email = $email");
    stmt.bindString("email", std::string(email));

    auto res = db_->query(stmt);
    if (res.is_err() || res.value().empty()) {
        return std::nullopt;
    }
    return rowToUserRecord(res.value().front());
}

uint64_t DatabaseUserRepository::create(UserRecord record) {
    if (!db_ || !db_->isConnected()) {
        return 0;
    }

    const auto nowUs = toMicros(std::chrono::system_clock::now());

    PreparedStatement stmt(
        "INSERT INTO cgs_auth_users "
        "(username, email, password_hash, salt, status, roles, created_at_us, updated_at_us) "
        "VALUES ($username, $email, $password_hash, $salt, $status, $roles, "
        "$created_at_us, $updated_at_us) RETURNING id");
    stmt.bindString("username", std::move(record.username))
        .bindString("email", std::move(record.email))
        .bindString("password_hash", std::move(record.passwordHash))
        .bindString("salt", std::move(record.salt))
        .bindInt("status", static_cast<std::int64_t>(record.status))
        .bindString("roles", serializeRoles(record.roles))
        .bindInt("created_at_us", nowUs)
        .bindInt("updated_at_us", nowUs);

    auto res = db_->query(stmt);
    if (res.is_err() || res.value().empty()) {
        return 0;
    }
    return static_cast<uint64_t>(extractInt64(res.value().front(), "id", 0));
}

bool DatabaseUserRepository::update(const UserRecord& record) {
    if (!db_ || !db_->isConnected()) {
        return false;
    }

    const auto nowUs = toMicros(std::chrono::system_clock::now());

    PreparedStatement stmt(
        "UPDATE cgs_auth_users SET username = $username, email = $email, "
        "password_hash = $password_hash, salt = $salt, status = $status, "
        "roles = $roles, updated_at_us = $updated_at_us "
        "WHERE id = $id RETURNING id");
    stmt.bindString("username", record.username)
        .bindString("email", record.email)
        .bindString("password_hash", record.passwordHash)
        .bindString("salt", record.salt)
        .bindInt("status", static_cast<std::int64_t>(record.status))
        .bindString("roles", serializeRoles(record.roles))
        .bindInt("updated_at_us", nowUs)
        .bindInt("id", static_cast<std::int64_t>(record.id));

    auto res = db_->query(stmt);
    return res.is_ok() && !res.value().empty();
}

}  // namespace cgs::service
