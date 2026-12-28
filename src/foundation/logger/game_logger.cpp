/// @file game_logger.cpp
/// @brief GameLogger implementation backed by kcenon::logger 2.0.0.

#include "cgs/foundation/game_logger.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <kcenon/common/interfaces/global_logger_registry.h>
#include <kcenon/common/interfaces/logger_interface.h>
#include <kcenon/logger/core/logger_builder.h>
#include <kcenon/logger/formatters/json_formatter.h>
#include <kcenon/logger/otlp/otel_context.h>
#include <kcenon/logger/security/signal_manager.h>
#include <kcenon/logger/writers/console_writer.h>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>

namespace cgs::foundation {

// ---------------------------------------------------------------------------
// Correlation / OpenTelemetry thread-local propagation
// ---------------------------------------------------------------------------

namespace {

thread_local std::string tl_correlationId;

kcenon::common::interfaces::log_level mapLevel(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Trace:
            return kcenon::common::interfaces::log_level::trace;
        case LogLevel::Debug:
            return kcenon::common::interfaces::log_level::debug;
        case LogLevel::Info:
            return kcenon::common::interfaces::log_level::info;
        case LogLevel::Warning:
            return kcenon::common::interfaces::log_level::warning;
        case LogLevel::Error:
            return kcenon::common::interfaces::log_level::error;
        case LogLevel::Critical:
            return kcenon::common::interfaces::log_level::critical;
        case LogLevel::Off:
            return kcenon::common::interfaces::log_level::off;
    }
    return kcenon::common::interfaces::log_level::info;
}

constexpr std::array<LogLevel, kLogCategoryCount> kDefaultCategoryLevels = {
    LogLevel::Info,   // Core
    LogLevel::Debug,  // ECS
    LogLevel::Info,   // Network
    LogLevel::Info,   // Database
    LogLevel::Info,   // Plugin
    LogLevel::Debug,  // Combat
    LogLevel::Info,   // World
    LogLevel::Debug   // AI
};

std::string formatContextText(const LogContext& ctx) {
    std::ostringstream oss;
    bool first = true;

    auto append = [&](std::string_view key, std::string_view val) {
        if (!first) {
            oss << ", ";
        }
        oss << key << '=' << val;
        first = false;
    };

    if (ctx.entityId && ctx.entityId->isValid()) {
        append("entity_id", std::to_string(ctx.entityId->value()));
    }
    if (ctx.playerId && ctx.playerId->isValid()) {
        append("player_id", std::to_string(ctx.playerId->value()));
    }
    if (ctx.sessionId && ctx.sessionId->isValid()) {
        append("session_id", std::to_string(ctx.sessionId->value()));
    }
    if (ctx.traceId && !ctx.traceId->empty()) {
        append("trace_id", *ctx.traceId);
    }
    for (const auto& [key, val] : ctx.extra) {
        append(key, val);
    }

    return oss.str();
}

std::string formatJsonWithKcenon(LogLevel level,
                                 LogCategory cat,
                                 std::string_view msg,
                                 const LogContext& ctx) {
    kcenon::logger::format_options opts;
    opts.pretty_print = false;
    opts.include_timestamp = true;
    opts.include_level = true;
    opts.include_thread_id = false;
    opts.include_source_location = false;
    opts.use_colors = false;

    static const kcenon::logger::json_formatter formatter(opts);

    kcenon::logger::log_entry entry(mapLevel(level), msg);
    entry.category = kcenon::logger::small_string_128(logCategoryName(cat));

    // Attach OpenTelemetry trace context if present on the current thread.
    if (auto otelCtx = kcenon::logger::otlp::otel_context_storage::get();
        otelCtx && otelCtx->is_valid()) {
        entry.otel_ctx = std::move(*otelCtx);
    }

    kcenon::logger::log_fields fields;
    const std::string& corrId =
        (ctx.traceId && !ctx.traceId->empty()) ? *ctx.traceId : tl_correlationId;
    if (!corrId.empty()) {
        fields.emplace("correlation_id", corrId);
    }
    if (ctx.entityId && ctx.entityId->isValid()) {
        fields.emplace("entity_id", static_cast<int64_t>(ctx.entityId->value()));
    }
    if (ctx.playerId && ctx.playerId->isValid()) {
        fields.emplace("player_id", static_cast<int64_t>(ctx.playerId->value()));
    }
    if (ctx.sessionId && ctx.sessionId->isValid()) {
        fields.emplace("session_id", static_cast<int64_t>(ctx.sessionId->value()));
    }
    for (const auto& [key, val] : ctx.extra) {
        fields.emplace(key, val);
    }
    if (!fields.empty()) {
        entry.fields = std::move(fields);
    }

    return formatter.format(entry);
}

std::shared_ptr<kcenon::logger::logger> buildDefaultKcenonLogger() {
    auto built =
        kcenon::logger::logger_builder()
            .with_async(false)
            .with_min_level(kcenon::logger::log_level::trace)
            .add_writer("console", std::make_unique<kcenon::logger::console_writer>(false, false))
            .build();
    if (built.has_value() && built.value()) {
        return std::shared_ptr<kcenon::logger::logger>(std::move(built.value()));
    }
    auto fallback = std::make_shared<kcenon::logger::logger>(false);
    fallback->set_level(kcenon::logger::log_level::trace);
    return fallback;
}

}  // namespace

std::string generateCorrelationId() {
    thread_local std::mt19937_64 gen(std::random_device{}());
    std::uniform_int_distribution<uint64_t> dist;

    uint64_t hi = dist(gen);
    uint64_t lo = dist(gen);

    hi = (hi & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    lo = (lo & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;

    char buf[37];
    std::snprintf(buf,
                  sizeof(buf),
                  "%08x-%04x-%04x-%04x-%012llx",
                  static_cast<uint32_t>(hi >> 32),
                  static_cast<uint16_t>((hi >> 16) & 0xFFFF),
                  static_cast<uint16_t>(hi & 0xFFFF),
                  static_cast<uint16_t>(lo >> 48),
                  static_cast<unsigned long long>(lo & 0x0000FFFFFFFFFFFFULL));
    return buf;
}

CorrelationScope::CorrelationScope(std::string correlationId)
    : previous_(std::move(tl_correlationId)) {
    tl_correlationId = std::move(correlationId);
    if (auto existing = kcenon::logger::otlp::otel_context_storage::get()) {
        hadOtelContext_ = true;
        previousTraceId_ = existing->trace_id;
        previousSpanId_ = existing->span_id;
        previousTraceFlags_ = existing->trace_flags;
        previousTraceState_ = existing->trace_state;
    }
}

CorrelationScope::CorrelationScope(std::string traceId, std::string spanId)
    : previous_(std::move(tl_correlationId)) {
    tl_correlationId = traceId;
    if (auto existing = kcenon::logger::otlp::otel_context_storage::get()) {
        hadOtelContext_ = true;
        previousTraceId_ = existing->trace_id;
        previousSpanId_ = existing->span_id;
        previousTraceFlags_ = existing->trace_flags;
        previousTraceState_ = existing->trace_state;
    }
    kcenon::logger::otlp::otel_context otelCtx;
    otelCtx.trace_id = std::move(traceId);
    otelCtx.span_id = std::move(spanId);
    otelCtx.trace_flags = "01";
    kcenon::logger::otlp::otel_context_storage::set(otelCtx);
}

CorrelationScope::~CorrelationScope() {
    tl_correlationId = std::move(previous_);
    if (hadOtelContext_) {
        kcenon::logger::otlp::otel_context prev;
        prev.trace_id = std::move(previousTraceId_);
        prev.span_id = std::move(previousSpanId_);
        prev.trace_flags = std::move(previousTraceFlags_);
        prev.trace_state = std::move(previousTraceState_);
        kcenon::logger::otlp::otel_context_storage::set(prev);
    } else {
        kcenon::logger::otlp::otel_context_storage::clear();
    }
}

const std::string& CorrelationScope::current() {
    return tl_correlationId;
}

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct GameLogger::Impl {
    std::array<std::atomic<LogLevel>, kLogCategoryCount> categoryLevels;
    std::array<std::string, kLogCategoryCount> loggerNames;
    std::atomic<bool> jsonMode{false};
    std::atomic<bool> crashSafeEnabled{false};

    // Real kcenon::logger::logger directly implements kcenon::common::interfaces::ILogger
    // and kcenon::logger::security::critical_logger_interface, ensuring GameLogger never
    // silently drops logs into NullLogger at runtime and supports crash-safe emergency flush.
    std::shared_ptr<kcenon::logger::logger> nativeLogger;
    std::shared_ptr<kcenon::common::interfaces::ILogger> fallbackAdapter;
    std::unique_ptr<kcenon::logger::security::signal_manager> signalManager;
    mutable std::mutex crashSafeMutex;

    Impl() : nativeLogger(buildDefaultKcenonLogger()), fallbackAdapter(nativeLogger) {
        for (std::size_t i = 0; i < kLogCategoryCount; ++i) {
            categoryLevels[i].store(kDefaultCategoryLevels[i], std::memory_order_relaxed);
            loggerNames[i] =
                std::string("cgs.") + std::string(logCategoryName(static_cast<LogCategory>(i)));
        }
    }

    ~Impl() {
        std::lock_guard lock(crashSafeMutex);
        if (signalManager && nativeLogger) {
            signalManager->unregister_logger(nativeLogger.get());
            signalManager.reset();
        }
    }

    std::shared_ptr<kcenon::common::interfaces::ILogger> getLogger(LogCategory cat) const {
        auto idx = static_cast<std::size_t>(cat);
        if (idx >= kLogCategoryCount) {
            return fallbackAdapter;
        }
        auto& registry = kcenon::common::interfaces::GlobalLoggerRegistry::instance();
        const auto nullLogger = kcenon::common::interfaces::GlobalLoggerRegistry::null_logger();

        auto named = registry.get_logger(loggerNames[idx]);
        if (named && named != nullLogger) {
            return named;
        }
        auto defaultLogger = registry.get_default_logger();
        if (defaultLogger && defaultLogger != nullLogger) {
            return defaultLogger;
        }
        return fallbackAdapter;
    }
};

// ---------------------------------------------------------------------------
// Construction / Destruction / Move
// ---------------------------------------------------------------------------
GameLogger::GameLogger() : impl_(std::make_unique<Impl>()) {}

GameLogger::~GameLogger() = default;

GameLogger::GameLogger(GameLogger&&) noexcept = default;
GameLogger& GameLogger::operator=(GameLogger&&) noexcept = default;

// ---------------------------------------------------------------------------
// log()
// ---------------------------------------------------------------------------
void GameLogger::log(LogLevel level, LogCategory cat, std::string_view msg) {
    if (!isEnabled(level, cat)) {
        return;
    }

    auto logger = impl_->getLogger(cat);
    auto kcLevel = mapLevel(level);

    if (impl_->jsonMode.load(std::memory_order_acquire)) {
        logger->log(kcLevel, formatJsonWithKcenon(level, cat, msg, {}));
        return;
    }

    std::string formatted;
    formatted.reserve(msg.size() + 16);
    formatted += '[';
    formatted += logCategoryName(cat);
    formatted += "] ";
    formatted += msg;

    logger->log(kcLevel, formatted);
}

// ---------------------------------------------------------------------------
// logWithContext()
// ---------------------------------------------------------------------------
void GameLogger::logWithContext(LogLevel level,
                                LogCategory cat,
                                std::string_view msg,
                                const LogContext& ctx) {
    if (!isEnabled(level, cat)) {
        return;
    }

    auto logger = impl_->getLogger(cat);
    auto kcLevel = mapLevel(level);

    if (impl_->jsonMode.load(std::memory_order_acquire)) {
        logger->log(kcLevel, formatJsonWithKcenon(level, cat, msg, ctx));
        return;
    }

    std::string ctxStr = formatContextText(ctx);

    std::string formatted;
    formatted.reserve(msg.size() + ctxStr.size() + 20);
    formatted += '[';
    formatted += logCategoryName(cat);
    formatted += "] ";
    formatted += msg;
    if (!ctxStr.empty()) {
        formatted += " {";
        formatted += ctxStr;
        formatted += '}';
    }

    logger->log(kcLevel, formatted);
}

// ---------------------------------------------------------------------------
// JSON & Crash-Safe Modes
// ---------------------------------------------------------------------------
void GameLogger::setJsonMode(bool enabled) {
    impl_->jsonMode.store(enabled, std::memory_order_release);
}

bool GameLogger::isJsonMode() const {
    return impl_->jsonMode.load(std::memory_order_acquire);
}

void GameLogger::enableCrashSafeMode(bool enabled) {
    std::lock_guard lock(impl_->crashSafeMutex);
    if (enabled) {
        if (!impl_->signalManager) {
            impl_->signalManager = std::make_unique<kcenon::logger::security::signal_manager>();
        }
        if (impl_->nativeLogger) {
            impl_->signalManager->register_logger(impl_->nativeLogger.get());
        }
        impl_->crashSafeEnabled.store(true, std::memory_order_release);
    } else {
        if (impl_->signalManager && impl_->nativeLogger) {
            impl_->signalManager->unregister_logger(impl_->nativeLogger.get());
        }
        impl_->crashSafeEnabled.store(false, std::memory_order_release);
    }
}

bool GameLogger::isCrashSafeMode() const {
    return impl_->crashSafeEnabled.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// Category level control
// ---------------------------------------------------------------------------
void GameLogger::setCategoryLevel(LogCategory cat, LogLevel minLevel) {
    auto idx = static_cast<std::size_t>(cat);
    if (idx < kLogCategoryCount) {
        impl_->categoryLevels[idx].store(minLevel, std::memory_order_release);
    }
}

LogLevel GameLogger::getCategoryLevel(LogCategory cat) const {
    auto idx = static_cast<std::size_t>(cat);
    if (idx < kLogCategoryCount) {
        return impl_->categoryLevels[idx].load(std::memory_order_acquire);
    }
    return LogLevel::Off;
}

bool GameLogger::isEnabled(LogLevel level, LogCategory cat) const {
    auto idx = static_cast<std::size_t>(cat);
    if (idx >= kLogCategoryCount) {
        return false;
    }
    auto minLevel = impl_->categoryLevels[idx].load(std::memory_order_acquire);
    return static_cast<uint8_t>(level) >= static_cast<uint8_t>(minLevel);
}

// ---------------------------------------------------------------------------
// flush()
// ---------------------------------------------------------------------------
GameResult<void> GameLogger::flush() {
    auto& registry = kcenon::common::interfaces::GlobalLoggerRegistry::instance();
    const auto nullLogger = kcenon::common::interfaces::GlobalLoggerRegistry::null_logger();
    auto defaultLogger = registry.get_default_logger();
    if (defaultLogger && defaultLogger != nullLogger) {
        auto regRes = defaultLogger->flush();
        if (regRes.is_err()) {
            return GameResult<void>::err(
                makeError(ErrorCode::LoggerFlushFailed, "failed to flush registry logger"));
        }
    }

    auto nativeRes = impl_->fallbackAdapter->flush();
    if (nativeRes.is_err()) {
        return GameResult<void>::err(
            makeError(ErrorCode::LoggerFlushFailed, "failed to flush kcenon logger"));
    }
    return GameResult<void>::ok(std::monostate{});
}

// ---------------------------------------------------------------------------
// instance()
// ---------------------------------------------------------------------------
GameLogger& GameLogger::instance() {
    static GameLogger inst;
    return inst;
}

}  // namespace cgs::foundation
