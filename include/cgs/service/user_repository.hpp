#pragma once

/// @file user_repository.hpp
/// @brief User persistence interface, in-memory implementation, and persistent
///        SQL (PostgreSQL / SQLite) implementation backed by GameDatabase.
///
/// Abstracts user storage so the AuthServer can work with any backend
/// (in-memory for unit tests, PostgreSQL or SQLite via GameDatabase for
/// production services).
///
/// @see SRS-SVC-001.1
/// @see SRS-SVC-001.2

#include "cgs/foundation/game_database.hpp"
#include "cgs/foundation/game_result.hpp"
#include "cgs/service/auth_types.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>

namespace cgs::service {

/// Abstract interface for user persistence.
///
/// Implementations must be thread-safe when shared across threads.
class IUserRepository {
public:
    virtual ~IUserRepository() = default;

    /// Find a user by their unique ID.
    [[nodiscard]] virtual std::optional<UserRecord> findById(uint64_t id) const = 0;

    /// Find a user by username (case-sensitive).
    [[nodiscard]] virtual std::optional<UserRecord> findByUsername(
        std::string_view username) const = 0;

    /// Find a user by email (case-sensitive).
    [[nodiscard]] virtual std::optional<UserRecord> findByEmail(std::string_view email) const = 0;

    /// Create a new user, returning the assigned ID.
    virtual uint64_t create(UserRecord record) = 0;

    /// Update an existing user record. Returns false if user not found.
    virtual bool update(const UserRecord& record) = 0;
};

/// Thread-safe in-memory user repository for testing and development.
///
/// Production deployments should use DatabaseUserRepository.
class InMemoryUserRepository : public IUserRepository {
public:
    [[nodiscard]] std::optional<UserRecord> findById(uint64_t id) const override;

    [[nodiscard]] std::optional<UserRecord> findByUsername(
        std::string_view username) const override;

    [[nodiscard]] std::optional<UserRecord> findByEmail(std::string_view email) const override;

    uint64_t create(UserRecord record) override;

    bool update(const UserRecord& record) override;

private:
    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, UserRecord> users_;
    uint64_t nextId_ = 1;
};

/// Persistent SQL user repository backed by GameDatabase (PostgreSQL or SQLite)
/// using wire-bound prepared statements.
class DatabaseUserRepository : public IUserRepository {
public:
    explicit DatabaseUserRepository(std::shared_ptr<cgs::foundation::GameDatabase> db);

    /// Create the cgs_auth_users table if it does not exist.
    [[nodiscard]] cgs::foundation::GameResult<void> initializeSchema();

    [[nodiscard]] std::optional<UserRecord> findById(uint64_t id) const override;

    [[nodiscard]] std::optional<UserRecord> findByUsername(
        std::string_view username) const override;

    [[nodiscard]] std::optional<UserRecord> findByEmail(std::string_view email) const override;

    uint64_t create(UserRecord record) override;

    bool update(const UserRecord& record) override;

private:
    std::shared_ptr<cgs::foundation::GameDatabase> db_;
};

}  // namespace cgs::service
