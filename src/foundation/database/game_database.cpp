/// @file game_database.cpp
/// @brief GameDatabase implementation backed by kcenon::database::core::pool::connection_pool
///        and wire-protocol prepared statements (PostgreSQL and SQLite).

#include "cgs/foundation/game_database.hpp"

#include "cgs/foundation/game_metrics.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <kcenon/database/backends/postgresql_backend.h>
#include <kcenon/database/backends/sqlite_backend.h>
#include <kcenon/database/core/connection_pool.h>
#include <kcenon/database/core/database_backend.h>
#include <kcenon/database/monitoring/pool_metrics.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace cgs::foundation {

namespace {

// ---------------------------------------------------------------------------
// Helpers: config parsing, value conversion, and SQL classification
// ---------------------------------------------------------------------------

kcenon::database::core::connection_config parseConnectionConfig(const DatabaseConfig& config) {
    auto cfg = kcenon::database::core::connection_config::from_string(config.connectionString);
    if (config.dbType == DatabaseType::SQLite && cfg.database.empty()) {
        cfg.database =
            config.connectionString.empty() ? std::string(":memory:") : config.connectionString;
    }
    return cfg;
}

QueryResult convertResult(const kcenon::database::core::database_result& kcResult) {
    QueryResult result;
    result.reserve(kcResult.size());

    for (const auto& kcRow : kcResult) {
        DbRow row;
        for (const auto& [col, val] : kcRow) {
            const auto& key = col;
            std::visit(
                [&row, &key](auto&& arg) {
                    using T = std::decay_t<decltype(arg)>;
                    if constexpr (std::is_same_v<T, std::nullptr_t>) {
                        row[key] = DbNull{};
                    } else if constexpr (std::is_same_v<T, std::string>) {
                        row[key] = arg;
                    } else if constexpr (std::is_same_v<T, std::int64_t>) {
                        row[key] = arg;
                    } else if constexpr (std::is_same_v<T, double>) {
                        row[key] = arg;
                    } else if constexpr (std::is_same_v<T, bool>) {
                        row[key] = arg;
                    } else {
                        row[key] = DbNull{};
                    }
                },
                val);
        }
        result.push_back(std::move(row));
    }
    return result;
}

std::vector<kcenon::database::core::database_value> toKcenonParams(
    const std::vector<DbValue>& params) {
    std::vector<kcenon::database::core::database_value> out;
    out.reserve(params.size());
    for (const auto& val : params) {
        std::visit(
            [&out](const auto& arg) {
                using T = std::decay_t<decltype(arg)>;
                if constexpr (std::is_same_v<T, DbNull>) {
                    out.emplace_back(nullptr);
                } else {
                    out.emplace_back(arg);
                }
            },
            val);
    }
    return out;
}

bool isIdentStart(char c) noexcept {
    const auto uc = static_cast<unsigned char>(c);
    return std::isalpha(uc) != 0 || c == '_';
}

bool isIdentChar(char c) noexcept {
    const auto uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '_';
}

bool startsWithKeyword(std::string_view sql, std::string_view keyword) noexcept {
    std::size_t i = 0;
    while (i < sql.size() && std::isspace(static_cast<unsigned char>(sql[i])) != 0) {
        ++i;
    }
    if (sql.size() - i < keyword.size()) {
        return false;
    }
    for (std::size_t k = 0; k < keyword.size(); ++k) {
        if (std::toupper(static_cast<unsigned char>(sql[i + k])) !=
            std::toupper(static_cast<unsigned char>(keyword[k]))) {
            return false;
        }
    }
    if (i + keyword.size() == sql.size()) {
        return true;
    }
    const char next = sql[i + keyword.size()];
    return !isIdentChar(next);
}

bool containsReturningClause(std::string_view sql) noexcept {
    constexpr std::string_view kReturning = "RETURNING";
    if (sql.size() < kReturning.size()) {
        return false;
    }
    bool inSingleQuote = false;
    bool inDoubleQuote = false;
    for (std::size_t i = 0; i < sql.size(); ++i) {
        const char c = sql[i];
        if (c == '\'' && !inDoubleQuote) {
            if (inSingleQuote && i + 1 < sql.size() && sql[i + 1] == '\'') {
                ++i;
                continue;
            }
            inSingleQuote = !inSingleQuote;
            continue;
        }
        if (c == '"' && !inSingleQuote) {
            inDoubleQuote = !inDoubleQuote;
            continue;
        }
        if (inSingleQuote || inDoubleQuote) {
            continue;
        }
        if (i + kReturning.size() <= sql.size()) {
            const bool leftBoundary = (i == 0 || !isIdentChar(sql[i - 1]));
            const bool rightBoundary =
                (i + kReturning.size() == sql.size() || !isIdentChar(sql[i + kReturning.size()]));
            if (leftBoundary && rightBoundary) {
                bool match = true;
                for (std::size_t k = 0; k < kReturning.size(); ++k) {
                    if (std::toupper(static_cast<unsigned char>(sql[i + k])) != kReturning[k]) {
                        match = false;
                        break;
                    }
                }
                if (match) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool returnsResultRows(std::string_view sql) noexcept {
    return startsWithKeyword(sql, "SELECT") || startsWithKeyword(sql, "WITH") ||
           startsWithKeyword(sql, "PRAGMA") || containsReturningClause(sql);
}

ErrorCode mapAcquireErrorCode(std::string_view message) noexcept {
    std::string lower;
    lower.reserve(message.size());
    for (char c : message) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (lower.find("timeout") != std::string::npos ||
        lower.find("timed out") != std::string::npos) {
        return ErrorCode::ConnectionPoolTimeout;
    }
    return ErrorCode::ConnectionPoolExhausted;
}

}  // namespace

// ---------------------------------------------------------------------------
// PreparedStatement
// ---------------------------------------------------------------------------

PreparedStatement::PreparedStatement(std::string sql) : sql_(std::move(sql)) {}

PreparedStatement& PreparedStatement::bindString(std::string_view name, std::string value) {
    params_[std::string(name)] = std::move(value);
    return *this;
}

PreparedStatement& PreparedStatement::bindInt(std::string_view name, std::int64_t value) {
    params_[std::string(name)] = value;
    return *this;
}

PreparedStatement& PreparedStatement::bindDouble(std::string_view name, double value) {
    params_[std::string(name)] = value;
    return *this;
}

PreparedStatement& PreparedStatement::bindBool(std::string_view name, bool value) {
    params_[std::string(name)] = value;
    return *this;
}

PreparedStatement& PreparedStatement::bindNull(std::string_view name) {
    params_[std::string(name)] = DbNull{};
    return *this;
}

std::string_view PreparedStatement::sql() const noexcept {
    return sql_;
}

GameResult<CompiledStatement> PreparedStatement::compile(DatabaseType dbType) const {
    CompiledStatement out;
    out.sql.reserve(sql_.size());

    std::unordered_map<std::string, std::size_t> pgIndices;
    bool inSingleQuote = false;
    bool inDoubleQuote = false;

    for (std::size_t i = 0; i < sql_.size(); ++i) {
        const char c = sql_[i];

        if (c == '\'' && !inDoubleQuote) {
            out.sql.push_back(c);
            if (inSingleQuote && i + 1 < sql_.size() && sql_[i + 1] == '\'') {
                out.sql.push_back(sql_[++i]);
                continue;
            }
            inSingleQuote = !inSingleQuote;
            continue;
        }
        if (c == '"' && !inSingleQuote) {
            out.sql.push_back(c);
            inDoubleQuote = !inDoubleQuote;
            continue;
        }
        if (inSingleQuote || inDoubleQuote) {
            out.sql.push_back(c);
            continue;
        }

        if (c == '$' && i + 1 < sql_.size() && isIdentStart(sql_[i + 1])) {
            std::size_t end = i + 2;
            while (end < sql_.size() && isIdentChar(sql_[end])) {
                ++end;
            }
            std::string name = sql_.substr(i + 1, end - (i + 1));
            auto it = params_.find(name);
            if (it == params_.end()) {
                return GameResult<CompiledStatement>::err(
                    makeError(ErrorCode::PreparedStatementFailed, "unbound parameter: $" + name));
            }

            if (dbType == DatabaseType::PostgreSQL) {
                auto [idxIt, inserted] = pgIndices.emplace(name, out.params.size() + 1);
                if (inserted) {
                    out.params.push_back(it->second);
                }
                out.sql.push_back('$');
                out.sql += std::to_string(idxIt->second);
            } else {
                out.sql.push_back('?');
                out.params.push_back(it->second);
            }

            i = end - 1;
            continue;
        }

        out.sql.push_back(c);
    }

    return GameResult<CompiledStatement>::ok(std::move(out));
}

std::string PreparedStatement::resolve() const {
    std::string resolved = sql_;

    for (const auto& [name, val] : params_) {
        std::string placeholder = "$" + name;
        std::string replacement;

        std::visit(
            [&](auto&& arg) {
                using T = std::decay_t<decltype(arg)>;
                if constexpr (std::is_same_v<T, DbNull>) {
                    replacement = "NULL";
                } else if constexpr (std::is_same_v<T, std::string>) {
                    std::string escaped;
                    escaped.reserve(arg.size() + 2);
                    escaped += '\'';
                    for (char c : arg) {
                        if (c == '\'') {
                            escaped += "''";
                        } else {
                            escaped += c;
                        }
                    }
                    escaped += '\'';
                    replacement = std::move(escaped);
                } else if constexpr (std::is_same_v<T, std::int64_t>) {
                    replacement = std::to_string(arg);
                } else if constexpr (std::is_same_v<T, double>) {
                    replacement = std::to_string(arg);
                } else if constexpr (std::is_same_v<T, bool>) {
                    replacement = arg ? "TRUE" : "FALSE";
                }
            },
            val);

        std::size_t pos = 0;
        while ((pos = resolved.find(placeholder, pos)) != std::string::npos) {
            auto endPos = pos + placeholder.size();
            if (endPos < resolved.size() && isIdentChar(resolved[endPos])) {
                pos = endPos;
                continue;
            }
            resolved.replace(pos, placeholder.size(), replacement);
            pos += replacement.size();
        }
    }

    return resolved;
}

void PreparedStatement::clearBindings() {
    params_.clear();
}

// ---------------------------------------------------------------------------
// Transaction::Impl
// ---------------------------------------------------------------------------

struct Transaction::Impl {
    kcenon::database::core::pool::pooled_connection lease;
    DatabaseType dbType = DatabaseType::PostgreSQL;
    bool active = true;
};

Transaction::Transaction(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Transaction::~Transaction() {
    if (impl_ && impl_->active && impl_->lease.valid()) {
        auto res = impl_->lease->rollback_transaction();
        if (res.is_err()) {
            impl_->lease.mark_broken();
        }
        impl_->active = false;
        impl_->lease.release();
    }
}

Transaction::Transaction(Transaction&& other) noexcept = default;

Transaction& Transaction::operator=(Transaction&& other) noexcept {
    if (this != &other) {
        if (impl_ && impl_->active && impl_->lease.valid()) {
            auto res = impl_->lease->rollback_transaction();
            if (res.is_err()) {
                impl_->lease.mark_broken();
            }
            impl_->active = false;
            impl_->lease.release();
        }
        impl_ = std::move(other.impl_);
    }
    return *this;
}

GameResult<void> Transaction::commit() {
    if (!impl_ || !impl_->active || !impl_->lease.valid()) {
        return GameResult<void>::err(
            makeError(ErrorCode::TransactionFailed, "transaction not active"));
    }

    auto result = impl_->lease->commit_transaction();
    impl_->active = false;
    if (result.is_err()) {
        impl_->lease.mark_broken();
    }
    impl_->lease.release();

    if (result.is_err()) {
        return GameResult<void>::err(
            makeError(ErrorCode::TransactionFailed, "commit failed: " + result.error().message));
    }
    return GameResult<void>::ok(std::monostate{});
}

GameResult<void> Transaction::rollback() {
    if (!impl_ || !impl_->active || !impl_->lease.valid()) {
        return GameResult<void>::err(
            makeError(ErrorCode::TransactionFailed, "transaction not active"));
    }

    auto result = impl_->lease->rollback_transaction();
    impl_->active = false;
    if (result.is_err()) {
        impl_->lease.mark_broken();
    }
    impl_->lease.release();

    if (result.is_err()) {
        return GameResult<void>::err(
            makeError(ErrorCode::TransactionFailed, "rollback failed: " + result.error().message));
    }
    return GameResult<void>::ok(std::monostate{});
}

GameResult<QueryResult> Transaction::query(std::string_view sql) {
    if (!impl_ || !impl_->active || !impl_->lease.valid()) {
        return GameResult<QueryResult>::err(
            makeError(ErrorCode::TransactionFailed, "transaction not active"));
    }

    auto result = impl_->lease->select_query(std::string(sql));
    if (result.is_err()) {
        return GameResult<QueryResult>::err(
            makeError(ErrorCode::QueryFailed, result.error().message));
    }

    return GameResult<QueryResult>::ok(convertResult(result.value()));
}

GameResult<QueryResult> Transaction::query(const PreparedStatement& stmt) {
    if (!impl_ || !impl_->active || !impl_->lease.valid()) {
        return GameResult<QueryResult>::err(
            makeError(ErrorCode::TransactionFailed, "transaction not active"));
    }

    auto compiled = stmt.compile(impl_->dbType);
    if (compiled.is_err()) {
        return GameResult<QueryResult>::err(compiled.error());
    }

    auto kcParams = toKcenonParams(compiled.value().params);
    auto result = impl_->lease->select_prepared(compiled.value().sql, kcParams);
    if (result.is_err()) {
        return GameResult<QueryResult>::err(
            makeError(ErrorCode::QueryFailed, result.error().message));
    }

    return GameResult<QueryResult>::ok(convertResult(result.value()));
}

GameResult<uint64_t> Transaction::execute(std::string_view sql) {
    if (!impl_ || !impl_->active || !impl_->lease.valid()) {
        return GameResult<uint64_t>::err(
            makeError(ErrorCode::TransactionFailed, "transaction not active"));
    }

    auto result = impl_->lease->execute_query(std::string(sql));
    if (result.is_err()) {
        return GameResult<uint64_t>::err(makeError(ErrorCode::QueryFailed, result.error().message));
    }

    return GameResult<uint64_t>::ok(0);
}

GameResult<uint64_t> Transaction::execute(const PreparedStatement& stmt) {
    if (!impl_ || !impl_->active || !impl_->lease.valid()) {
        return GameResult<uint64_t>::err(
            makeError(ErrorCode::TransactionFailed, "transaction not active"));
    }

    auto compiled = stmt.compile(impl_->dbType);
    if (compiled.is_err()) {
        return GameResult<uint64_t>::err(compiled.error());
    }

    auto kcParams = toKcenonParams(compiled.value().params);
    auto result = impl_->lease->execute_prepared(compiled.value().sql, kcParams);
    if (result.is_err()) {
        return GameResult<uint64_t>::err(makeError(ErrorCode::QueryFailed, result.error().message));
    }

    return GameResult<uint64_t>::ok(0);
}

bool Transaction::isActive() const noexcept {
    return impl_ && impl_->active && impl_->lease.valid();
}

// ---------------------------------------------------------------------------
// GameDatabase::Impl
// ---------------------------------------------------------------------------

struct GameDatabase::Impl {
    DatabaseConfig config;
    std::shared_ptr<kcenon::database::core::pool::connection_pool> pool;
    mutable std::mutex stateMutex;
    std::atomic<bool> connected{false};
    kcenon::database::monitoring::pool_metrics poolMetrics;

    std::shared_ptr<kcenon::database::core::pool::connection_pool> getPool() const {
        std::lock_guard lock(stateMutex);
        return pool;
    }

    static void publishPoolGauges(const kcenon::database::core::pool::pool_statistics& stats) {
        auto& metrics = GameMetrics::instance();
        metrics.setGauge("cgs_db_pool_active", static_cast<double>(stats.active_connections));
        metrics.setGauge("cgs_db_pool_idle", static_cast<double>(stats.idle_connections));
        metrics.setGauge("cgs_db_pool_total", static_cast<double>(stats.total_connections));
        metrics.setGauge("cgs_db_pool_waiters", static_cast<double>(stats.waiters));
    }

    static void clearPoolGauges() {
        auto& metrics = GameMetrics::instance();
        metrics.setGauge("cgs_db_pool_active", 0.0);
        metrics.setGauge("cgs_db_pool_idle", 0.0);
        metrics.setGauge("cgs_db_pool_total", 0.0);
        metrics.setGauge("cgs_db_pool_waiters", 0.0);
    }

    kcenon::database::Result<kcenon::database::core::pool::pooled_connection> acquireWithMetrics(
        const std::shared_ptr<kcenon::database::core::pool::connection_pool>& localPool) {
        auto& metrics = GameMetrics::instance();
        metrics.registerHistogram("cgs_db_pool_wait_ms", HistogramBuckets::defaultLatency());

        const auto start = std::chrono::steady_clock::now();
        auto leaseRes = localPool->acquire();
        const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start);
        const uint64_t waitUs =
            static_cast<uint64_t>(std::max<int64_t>(0, elapsedNs.count() / 1000));
        const double waitMs = static_cast<double>(elapsedNs.count()) / 1'000'000.0;

        const bool acquired = leaseRes.is_ok();
        poolMetrics.record_acquisition(waitUs, acquired);
        metrics.recordHistogram("cgs_db_pool_wait_ms", waitMs);
        if (!acquired) {
            poolMetrics.record_timeout();
            metrics.incrementCounter("cgs_db_pool_exhausted_total", 1);
        }

        const auto stats = localPool->stats();
        const uint64_t active = static_cast<uint64_t>(stats.active_connections);
        poolMetrics.current_active.store(active, std::memory_order_relaxed);
        uint64_t peak = poolMetrics.peak_active.load(std::memory_order_relaxed);
        while (active > peak && !poolMetrics.peak_active.compare_exchange_weak(
                                    peak, active, std::memory_order_relaxed)) {}

        publishPoolGauges(stats);
        metrics.setGauge(
            "cgs_db_pool_peak_active",
            static_cast<double>(poolMetrics.peak_active.load(std::memory_order_relaxed)));
        return leaseRes;
    }
};

// ---------------------------------------------------------------------------
// GameDatabase construction / destruction / move
// ---------------------------------------------------------------------------

GameDatabase::GameDatabase() : impl_(std::make_unique<Impl>()) {}

GameDatabase::~GameDatabase() {
    if (impl_) {
        disconnect();
    }
}

GameDatabase::GameDatabase(GameDatabase&&) noexcept = default;

GameDatabase& GameDatabase::operator=(GameDatabase&& other) noexcept {
    if (this != &other) {
        if (impl_) {
            disconnect();
        }
        impl_ = std::move(other.impl_);
    }
    return *this;
}

// ---------------------------------------------------------------------------
// connect()
// ---------------------------------------------------------------------------

GameResult<void> GameDatabase::connect(const DatabaseConfig& config) {
    if (impl_->connected.load(std::memory_order_acquire)) {
        return GameResult<void>::err(makeError(ErrorCode::AlreadyExists, "already connected"));
    }

    auto parsedCfg = parseConnectionConfig(config);
    const bool isSqliteMemory =
        (config.dbType == DatabaseType::SQLite && parsedCfg.database == ":memory:");

    kcenon::database::core::pool::pool_config poolCfg;
    poolCfg.min_size = isSqliteMemory ? 1u : static_cast<std::size_t>(config.minConnections);
    poolCfg.max_size =
        isSqliteMemory ? 1u
                       : std::max<std::size_t>(1u, static_cast<std::size_t>(config.maxConnections));
    if (poolCfg.min_size > poolCfg.max_size) {
        poolCfg.min_size = poolCfg.max_size;
    }
    poolCfg.acquire_timeout =
        std::chrono::duration_cast<std::chrono::milliseconds>(config.connectionTimeout);
    poolCfg.validate_on_acquire = true;

    struct FactoryErrorState {
        std::mutex mtx;
        std::string firstError;
    };
    auto errorState = std::make_shared<FactoryErrorState>();
    const DatabaseType dbType = config.dbType;

    auto factory = [dbType,
                    parsedCfg,
                    isSqliteMemory,
                    errorState]() -> std::unique_ptr<kcenon::database::core::database_backend> {
        std::unique_ptr<kcenon::database::core::database_backend> backend;
        switch (dbType) {
            case DatabaseType::PostgreSQL:
                backend = kcenon::database::backends::postgresql_backend::create();
                break;
            case DatabaseType::SQLite:
                backend = kcenon::database::backends::sqlite_backend::create();
                break;
        }
        if (!backend) {
            std::lock_guard lock(errorState->mtx);
            if (errorState->firstError.empty()) {
                errorState->firstError = "unsupported database backend";
            }
            return nullptr;
        }

        auto initRes = backend->initialize(parsedCfg);
        if (initRes.is_err()) {
            std::lock_guard lock(errorState->mtx);
            if (errorState->firstError.empty()) {
                errorState->firstError = initRes.error().message;
            }
            return nullptr;
        }

        if (dbType == DatabaseType::SQLite && !isSqliteMemory) {
            (void)backend->execute_query("PRAGMA journal_mode = WAL;");
            (void)backend->execute_query("PRAGMA busy_timeout = 5000;");
        }

        return backend;
    };

    auto createdPool = kcenon::database::core::pool::connection_pool::create(poolCfg, factory);
    auto stats = createdPool->stats();
    if (poolCfg.min_size > 0 && stats.total_connections < poolCfg.min_size) {
        createdPool->shutdown();
        std::string detail;
        {
            std::lock_guard lock(errorState->mtx);
            detail = errorState->firstError;
        }
        return GameResult<void>::err(
            makeError(ErrorCode::DatabaseError,
                      "failed to initialize connection pool" +
                          (detail.empty() ? std::string{} : ": " + detail)));
    }

    {
        std::lock_guard lock(impl_->stateMutex);
        impl_->config = config;
        impl_->pool = std::move(createdPool);
    }
    impl_->connected.store(true, std::memory_order_release);
    GameMetrics::instance().registerHistogram("cgs_db_pool_wait_ms",
                                              HistogramBuckets::defaultLatency());
    Impl::publishPoolGauges(stats);
    return GameResult<void>::ok(std::monostate{});
}

// ---------------------------------------------------------------------------
// disconnect()
// ---------------------------------------------------------------------------

void GameDatabase::disconnect() {
    impl_->connected.store(false, std::memory_order_release);

    std::shared_ptr<kcenon::database::core::pool::connection_pool> localPool;
    {
        std::lock_guard lock(impl_->stateMutex);
        localPool = std::move(impl_->pool);
    }
    if (localPool) {
        localPool->shutdown();
    }
    Impl::clearPoolGauges();
}

// ---------------------------------------------------------------------------
// isConnected()
// ---------------------------------------------------------------------------

bool GameDatabase::isConnected() const noexcept {
    return impl_->connected.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// query()
// ---------------------------------------------------------------------------

GameResult<QueryResult> GameDatabase::query(std::string_view sql) {
    if (!impl_->connected.load(std::memory_order_acquire)) {
        return GameResult<QueryResult>::err(
            makeError(ErrorCode::NotConnected, "not connected to database"));
    }

    auto pool = impl_->getPool();
    if (!pool) {
        return GameResult<QueryResult>::err(
            makeError(ErrorCode::NotConnected, "not connected to database"));
    }

    auto leaseRes = impl_->acquireWithMetrics(pool);
    if (leaseRes.is_err()) {
        return GameResult<QueryResult>::err(
            makeError(mapAcquireErrorCode(leaseRes.error().message), leaseRes.error().message));
    }

    auto& lease = leaseRes.value();
    auto result = lease->select_query(std::string(sql));
    if (result.is_err()) {
        return GameResult<QueryResult>::err(
            makeError(ErrorCode::QueryFailed, result.error().message));
    }

    return GameResult<QueryResult>::ok(convertResult(result.value()));
}

// ---------------------------------------------------------------------------
// execute()
// ---------------------------------------------------------------------------

GameResult<uint64_t> GameDatabase::execute(std::string_view sql) {
    if (!impl_->connected.load(std::memory_order_acquire)) {
        return GameResult<uint64_t>::err(
            makeError(ErrorCode::NotConnected, "not connected to database"));
    }

    auto pool = impl_->getPool();
    if (!pool) {
        return GameResult<uint64_t>::err(
            makeError(ErrorCode::NotConnected, "not connected to database"));
    }

    auto leaseRes = impl_->acquireWithMetrics(pool);
    if (leaseRes.is_err()) {
        return GameResult<uint64_t>::err(
            makeError(mapAcquireErrorCode(leaseRes.error().message), leaseRes.error().message));
    }

    auto& lease = leaseRes.value();
    auto result = lease->execute_query(std::string(sql));
    if (result.is_err()) {
        return GameResult<uint64_t>::err(makeError(ErrorCode::QueryFailed, result.error().message));
    }

    return GameResult<uint64_t>::ok(0);
}

// ---------------------------------------------------------------------------
// queryAsync()
// ---------------------------------------------------------------------------

std::future<GameResult<QueryResult>> GameDatabase::queryAsync(std::string_view sql) {
    auto sqlStr = std::string(sql);
    return std::async(
        std::launch::async,
        [this, sqlStr = std::move(sqlStr)]() -> GameResult<QueryResult> { return query(sqlStr); });
}

// ---------------------------------------------------------------------------
// prepare() & prepared execution
// ---------------------------------------------------------------------------

GameResult<PreparedStatement> GameDatabase::prepare(std::string_view sql) {
    if (!impl_->connected.load(std::memory_order_acquire)) {
        return GameResult<PreparedStatement>::err(
            makeError(ErrorCode::NotConnected, "not connected to database"));
    }

    return GameResult<PreparedStatement>::ok(PreparedStatement(std::string(sql)));
}

GameResult<QueryResult> GameDatabase::query(const PreparedStatement& stmt) {
    if (!impl_->connected.load(std::memory_order_acquire)) {
        return GameResult<QueryResult>::err(
            makeError(ErrorCode::NotConnected, "not connected to database"));
    }

    auto pool = impl_->getPool();
    if (!pool) {
        return GameResult<QueryResult>::err(
            makeError(ErrorCode::NotConnected, "not connected to database"));
    }

    auto compiled = stmt.compile(impl_->config.dbType);
    if (compiled.is_err()) {
        return GameResult<QueryResult>::err(compiled.error());
    }

    auto leaseRes = impl_->acquireWithMetrics(pool);
    if (leaseRes.is_err()) {
        return GameResult<QueryResult>::err(
            makeError(mapAcquireErrorCode(leaseRes.error().message), leaseRes.error().message));
    }

    auto kcParams = toKcenonParams(compiled.value().params);
    auto result = leaseRes.value()->select_prepared(compiled.value().sql, kcParams);
    if (result.is_err()) {
        return GameResult<QueryResult>::err(
            makeError(ErrorCode::QueryFailed, result.error().message));
    }

    return GameResult<QueryResult>::ok(convertResult(result.value()));
}

GameResult<uint64_t> GameDatabase::executeCommand(const PreparedStatement& stmt) {
    if (!impl_->connected.load(std::memory_order_acquire)) {
        return GameResult<uint64_t>::err(
            makeError(ErrorCode::NotConnected, "not connected to database"));
    }

    auto pool = impl_->getPool();
    if (!pool) {
        return GameResult<uint64_t>::err(
            makeError(ErrorCode::NotConnected, "not connected to database"));
    }

    auto compiled = stmt.compile(impl_->config.dbType);
    if (compiled.is_err()) {
        return GameResult<uint64_t>::err(compiled.error());
    }

    auto leaseRes = impl_->acquireWithMetrics(pool);
    if (leaseRes.is_err()) {
        return GameResult<uint64_t>::err(
            makeError(mapAcquireErrorCode(leaseRes.error().message), leaseRes.error().message));
    }

    auto kcParams = toKcenonParams(compiled.value().params);
    auto result = leaseRes.value()->execute_prepared(compiled.value().sql, kcParams);
    if (result.is_err()) {
        return GameResult<uint64_t>::err(makeError(ErrorCode::QueryFailed, result.error().message));
    }

    return GameResult<uint64_t>::ok(0);
}

GameResult<QueryResult> GameDatabase::execute(const PreparedStatement& stmt) {
    if (returnsResultRows(stmt.sql())) {
        return query(stmt);
    }

    auto cmdRes = executeCommand(stmt);
    if (cmdRes.is_err()) {
        return GameResult<QueryResult>::err(cmdRes.error());
    }
    return GameResult<QueryResult>::ok(QueryResult{});
}

// ---------------------------------------------------------------------------
// beginTransaction()
// ---------------------------------------------------------------------------

GameResult<Transaction> GameDatabase::beginTransaction() {
    if (!impl_->connected.load(std::memory_order_acquire)) {
        return GameResult<Transaction>::err(
            makeError(ErrorCode::NotConnected, "not connected to database"));
    }

    auto pool = impl_->getPool();
    if (!pool) {
        return GameResult<Transaction>::err(
            makeError(ErrorCode::NotConnected, "not connected to database"));
    }

    auto leaseRes = impl_->acquireWithMetrics(pool);
    if (leaseRes.is_err()) {
        return GameResult<Transaction>::err(
            makeError(mapAcquireErrorCode(leaseRes.error().message), leaseRes.error().message));
    }

    auto& lease = leaseRes.value();
    auto beginRes = lease->begin_transaction();
    if (beginRes.is_err()) {
        return GameResult<Transaction>::err(
            makeError(ErrorCode::TransactionFailed,
                      "failed to begin transaction: " + beginRes.error().message));
    }

    auto txnImpl = std::make_unique<Transaction::Impl>();
    txnImpl->lease = std::move(lease);
    txnImpl->dbType = impl_->config.dbType;
    txnImpl->active = true;

    return GameResult<Transaction>::ok(Transaction(std::move(txnImpl)));
}

// ---------------------------------------------------------------------------
// Pool information
// ---------------------------------------------------------------------------

DatabaseType GameDatabase::dbType() const noexcept {
    std::lock_guard lock(impl_->stateMutex);
    return impl_->config.dbType;
}

std::size_t GameDatabase::activeConnections() const noexcept {
    auto pool = impl_->getPool();
    return pool ? pool->stats().active_connections : 0u;
}

std::size_t GameDatabase::poolSize() const noexcept {
    auto pool = impl_->getPool();
    return pool ? pool->stats().total_connections : 0u;
}

}  // namespace cgs::foundation
