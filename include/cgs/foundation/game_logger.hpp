#pragma once

/// @file game_logger.hpp
/// @brief GameLogger backed by kcenon::logger 2.0.0 with category filtering,
///        structured context, built-in JSON formatting, OTel correlation, and
///        crash-safe flushing.

#include "cgs/foundation/game_result.hpp"
#include "cgs/foundation/types.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace cgs::foundation {

/// Log severity levels for the game framework.
enum class LogLevel : uint8_t {
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warning = 3,
    Error = 4,
    Critical = 5,
    Off = 6
};

/// Game-specific log categories for structured filtering.
enum class LogCategory : uint8_t {
    Core = 0,      ///< Core framework operations
    ECS = 1,       ///< Entity-Component-System
    Network = 2,   ///< Network communication
    Database = 3,  ///< Database operations
    Plugin = 4,    ///< Plugin lifecycle
    Combat = 5,    ///< Combat calculations
    World = 6,     ///< World/map operations
    AI = 7         ///< AI behavior
};

/// Total number of log categories.
inline constexpr std::size_t kLogCategoryCount = 8;

/// Return the string name for a log category.
constexpr std::string_view logCategoryName(LogCategory cat) {
    constexpr std::array<std::string_view, kLogCategoryCount> names = {
        "Core", "ECS", "Network", "Database", "Plugin", "Combat", "World", "AI"};
    auto idx = static_cast<std::size_t>(cat);
    return idx < kLogCategoryCount ? names[idx] : "Unknown";
}

/// Return the string name for a log level.
constexpr std::string_view logLevelName(LogLevel level) {
    switch (level) {
        case LogLevel::Trace:
            return "TRACE";
        case LogLevel::Debug:
            return "DEBUG";
        case LogLevel::Info:
            return "INFO";
        case LogLevel::Warning:
            return "WARNING";
        case LogLevel::Error:
            return "ERROR";
        case LogLevel::Critical:
            return "CRITICAL";
        case LogLevel::Off:
            return "OFF";
    }
    return "UNKNOWN";
}

/// Generate a UUID v4 correlation identifier.
[[nodiscard]] std::string generateCorrelationId();

/// RAII scope guard that propagates a correlation / trace identifier across
/// the current thread and kcenon::logger::otlp::otel_context_storage.
class CorrelationScope {
public:
    explicit CorrelationScope(std::string correlationId);
    CorrelationScope(std::string traceId, std::string spanId);
    ~CorrelationScope();

    CorrelationScope(const CorrelationScope&) = delete;
    CorrelationScope& operator=(const CorrelationScope&) = delete;

    /// Get the current thread's correlation ID (empty if none set).
    [[nodiscard]] static const std::string& current();

private:
    std::string previous_;
    bool hadOtelContext_ = false;
    std::string previousTraceId_;
    std::string previousSpanId_;
    std::string previousTraceFlags_;
    std::string previousTraceState_;
};

/// Structured context data attached to log entries.
struct LogContext {
    std::optional<EntityId> entityId;
    std::optional<PlayerId> playerId;
    std::optional<SessionId> sessionId;
    std::optional<std::string> traceId;
    std::unordered_map<std::string, std::string> extra;
};

/// Game-specific logger wrapping kcenon::logger 2.0.0.
///
/// Always provides a real kcenon::logger::logger backend (which directly
/// implements kcenon::common::interfaces::ILogger) when no external logger is
/// registered in GlobalLoggerRegistry (eliminating silent NullLogger drops).
class GameLogger {
public:
    GameLogger();
    ~GameLogger();

    GameLogger(const GameLogger&) = delete;
    GameLogger& operator=(const GameLogger&) = delete;
    GameLogger(GameLogger&&) noexcept;
    GameLogger& operator=(GameLogger&&) noexcept;

    /// Log a message under the given category.
    void log(LogLevel level, LogCategory cat, std::string_view msg);

    /// Log a message with structured context data.
    void logWithContext(LogLevel level,
                        LogCategory cat,
                        std::string_view msg,
                        const LogContext& ctx);

    /// Set the minimum log level for a category at runtime.
    void setCategoryLevel(LogCategory cat, LogLevel minLevel);

    /// Get the current minimum log level for a category.
    [[nodiscard]] LogLevel getCategoryLevel(LogCategory cat) const;

    /// Check if logging is enabled for the given level and category.
    [[nodiscard]] bool isEnabled(LogLevel level, LogCategory cat) const;

    /// Enable or disable JSON output mode (formatted by kcenon::logger::json_formatter).
    void setJsonMode(bool enabled);

    /// Check if JSON output mode is enabled.
    [[nodiscard]] bool isJsonMode() const;

    /// Enable or disable crash-safe logger signal handling and emergency flush
    /// backed by kcenon::logger::security::signal_manager.
    void enableCrashSafeMode(bool enabled);

    /// Check whether crash-safe logger mode is active.
    [[nodiscard]] bool isCrashSafeMode() const;

    /// Flush all buffered log messages.
    GameResult<void> flush();

    /// Get the global GameLogger singleton instance.
    static GameLogger& instance();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cgs::foundation

// ---------------------------------------------------------------------------
// Convenience macros (must be outside namespace — macros are global)
// ---------------------------------------------------------------------------

#ifndef CGS_MIN_LOG_LEVEL
#define CGS_MIN_LOG_LEVEL 0
#endif

#define CGS_LOG(level, cat, msg)                                                                  \
    do {                                                                                          \
        _Pragma("GCC diagnostic push") _Pragma(                                                   \
            "GCC diagnostic ignored \"-Wtype-limits\"") if (static_cast<int>(level) >=            \
                                                                CGS_MIN_LOG_LEVEL &&              \
                                                            ::cgs::foundation::GameLogger::       \
                                                                instance()                        \
                                                                    .isEnabled((level), (cat))) { \
            ::cgs::foundation::GameLogger::instance().log((level), (cat), (msg));                 \
        }                                                                                         \
        _Pragma("GCC diagnostic pop")                                                             \
    } while (0)

#define CGS_LOG_DEBUG(cat, msg) CGS_LOG(::cgs::foundation::LogLevel::Debug, (cat), (msg))

#define CGS_LOG_INFO(cat, msg) CGS_LOG(::cgs::foundation::LogLevel::Info, (cat), (msg))

#define CGS_LOG_WARN(cat, msg) CGS_LOG(::cgs::foundation::LogLevel::Warning, (cat), (msg))

#define CGS_LOG_ERROR(cat, msg) CGS_LOG(::cgs::foundation::LogLevel::Error, (cat), (msg))
