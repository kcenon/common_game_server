#pragma once

/// @file error_code.hpp
/// @brief Categorized negative error codes and kcenon error_category for CGS.

#include <cstdint>
#include <kcenon/common/error/error_category.h>
#include <kcenon/common/patterns/result.h>
#include <string>
#include <string_view>

namespace cgs::foundation {

/// Error codes categorized by subsystem using negative 100-code blocks in [-2599, -1000].
///
/// Follows kcenon::common::error conventions:
///   - 0 represents Success.
///   - Negative values represent errors (-1..-999 are allocated to kcenon core
///     systems, pacs_system, and file_trans_system; -1000+ is reserved for
///     downstream systems).
///   - Each CGS subsystem occupies a 100-value negative block so the error
///     source can be determined directly from the numeric value.
enum class ErrorCode : int {
    // Success
    Success = 0,

    // General (-1000 to -1099)
    Unknown = -1001,
    InvalidArgument = -1002,
    NotFound = -1003,
    AlreadyExists = -1004,
    NotImplemented = -1005,

    // Network (-1100 to -1199)
    NetworkError = -1100,
    ConnectionFailed = -1101,
    ConnectionLost = -1102,
    Timeout = -1103,
    SendFailed = -1104,
    ListenFailed = -1105,
    SessionNotFound = -1106,
    InvalidMessage = -1107,
    TlsHandshakeFailed = -1108,
    TlsCertificateInvalid = -1109,
    TlsNotSupported = -1110,
    BackpressureSaturated = -1111,
    RpcError = -1112,
    RpcUnavailable = -1113,
    RpcTimeout = -1114,

    // Database (-1200 to -1299)
    DatabaseError = -1200,
    QueryFailed = -1201,
    TransactionFailed = -1202,
    ConnectionPoolExhausted = -1203,
    ConnectionPoolTimeout = -1204,
    NotConnected = -1205,
    PreparedStatementFailed = -1206,

    // ECS (-1300 to -1399)
    EntityNotFound = -1300,
    ComponentNotFound = -1301,
    SystemError = -1302,

    // Plugin (-1400 to -1499)
    PluginLoadFailed = -1400,
    PluginNotFound = -1401,
    DependencyError = -1402,
    PluginAlreadyLoaded = -1403,
    PluginInvalidState = -1404,
    PluginVersionMismatch = -1405,
    PluginInitFailed = -1406,
    HotReloadFailed = -1407,
    HotReloadDisabled = -1408,
    StateSerializationFailed = -1409,
    StateDeserializationFailed = -1410,

    // Auth (-1500 to -1599)
    AuthenticationFailed = -1500,
    TokenExpired = -1501,
    InvalidToken = -1502,
    PermissionDenied = -1503,
    UserAlreadyExists = -1504,
    InvalidEmail = -1505,
    WeakPassword = -1506,
    RateLimitExceeded = -1507,
    TokenRevoked = -1508,
    InvalidCredentials = -1509,
    RefreshTokenExpired = -1510,
    InvalidUsername = -1511,

    // Config (-1600 to -1699)
    ConfigLoadFailed = -1600,
    ConfigKeyNotFound = -1601,
    ConfigTypeMismatch = -1602,

    // Thread (-1700 to -1799)
    ThreadError = -1700,
    JobScheduleFailed = -1701,
    JobNotFound = -1702,
    JobCancelled = -1703,
    JobTimeout = -1704,
    JobDependencyFailed = -1705,

    // Logger (-1800 to -1899)
    LoggerError = -1800,
    LoggerNotInitialized = -1801,
    LoggerFlushFailed = -1802,

    // Monitoring (-1900 to -1999)
    MonitoringError = -1900,
    MetricNotFound = -1901,
    InvalidMetricType = -1902,
    HistogramNotRegistered = -1903,

    // Serialization (-2000 to -2099)
    SerializationError = -2000,
    InvalidBinaryData = -2001,
    InvalidJsonData = -2002,

    // GameServer (-2100 to -2199)
    GameServerError = -2100,
    MapInstanceNotFound = -2101,
    MapInstanceLimitReached = -2102,
    MapInstanceInvalidState = -2103,
    GameLoopAlreadyRunning = -2104,
    GameLoopNotRunning = -2105,
    PlayerAlreadyInWorld = -2106,
    PlayerNotInWorld = -2107,
    InstanceFull = -2108,
    SystemSchedulerBuildFailed = -2109,

    // Lobby (-2200 to -2299)
    LobbyError = -2200,
    QueueFull = -2201,
    AlreadyInQueue = -2202,
    NotInQueue = -2203,
    InvalidRating = -2204,
    PartyNotFound = -2205,
    PartyFull = -2206,
    PlayerAlreadyInParty = -2207,
    NotPartyLeader = -2208,
    LobbyNotStarted = -2209,
    LobbyAlreadyStarted = -2210,
    NoServerAvailable = -2211,
    PlayerNotInParty = -2212,

    // DBProxy (-2300 to -2399)
    DBProxyError = -2300,
    CacheMiss = -2301,
    CacheInvalidation = -2302,
    ReplicaUnavailable = -2303,
    PrimaryUnavailable = -2304,
    QueryRoutingFailed = -2305,
    DBProxyNotStarted = -2306,

    // Gateway (-2400 to -2499)
    GatewayError = -2400,
    GatewayNotStarted = -2401,
    GatewayAlreadyStarted = -2402,
    ConnectionLimitReached = -2403,
    ClientNotAuthenticated = -2404,
    RouteNotFound = -2405,
    MigrationFailed = -2406,
    GatewayRateLimited = -2407,
    AuthTimeoutExpired = -2408,

    // Persistence (-2500 to -2599)
    PersistenceError = -2500,
    WalWriteFailed = -2501,
    WalReadFailed = -2502,
    WalCorrupted = -2503,
    WalTruncateFailed = -2504,
    SnapshotWriteFailed = -2505,
    SnapshotReadFailed = -2506,
    SnapshotCorrupted = -2507,
    RecoveryFailed = -2508,
    PersistenceNotStarted = -2509,
    PersistenceAlreadyStarted = -2510,
};

/// Return the subsystem name for a given error code.
[[nodiscard]] constexpr std::string_view errorSubsystem(ErrorCode code) noexcept {
    const int value = static_cast<int>(code);
    if (value == 0) {
        return "General";
    }
    if (value > 0) {
        return "Unknown";
    }
    switch ((-value) / 100) {
        case 10:
            return "General";
        case 11:
            return "Network";
        case 12:
            return "Database";
        case 13:
            return "ECS";
        case 14:
            return "Plugin";
        case 15:
            return "Auth";
        case 16:
            return "Config";
        case 17:
            return "Thread";
        case 18:
            return "Logger";
        case 19:
            return "Monitoring";
        case 20:
            return "Serialization";
        case 21:
            return "GameServer";
        case 22:
            return "Lobby";
        case 23:
            return "DBProxy";
        case 24:
            return "Gateway";
        case 25:
            return "Persistence";
        default:
            return "Unknown";
    }
}

/// Extract typed ErrorCode from a kcenon::common::error_info.
[[nodiscard]] constexpr ErrorCode errorCode(const kcenon::common::error_info& err) noexcept {
    return static_cast<ErrorCode>(err.code);
}

/// Decentralized kcenon::common::error_category implementation for common_game_server.
class cgs_error_category final : public kcenon::common::error_category {
public:
    [[nodiscard]] static const cgs_error_category& instance() noexcept {
        static const cgs_error_category inst;
        return inst;
    }

    [[nodiscard]] std::string_view name() const noexcept override { return "cgs"; }

    [[nodiscard]] std::string message(int code) const override {
        const auto ec = static_cast<ErrorCode>(code);
        if (ec == ErrorCode::Success) {
            return "Success";
        }
        const auto subsystem = errorSubsystem(ec);
        return std::string(subsystem) + " error (" + std::to_string(code) + ")";
    }

private:
    cgs_error_category() = default;
};

/// Create a category-backed typed_error_code from a CGS ErrorCode.
[[nodiscard]] inline kcenon::common::typed_error_code make_typed_error_code(
    ErrorCode code) noexcept {
    return kcenon::common::typed_error_code(static_cast<int>(code), cgs_error_category::instance());
}

}  // namespace cgs::foundation
