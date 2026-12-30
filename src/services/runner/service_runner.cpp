/// @file service_runner.cpp
/// @brief Shared service entry-point utilities backed by kcenon::common 2.0.0.

#include "cgs/service/service_runner.hpp"

#include "cgs/foundation/game_logger.hpp"
#include "cgs/foundation/game_metrics.hpp"

#include <cctype>
#include <cstdlib>
#include <optional>
#include <thread>

namespace cgs::service {

// -- ServiceBootstrap --------------------------------------------------------

ServiceBootstrap::ServiceBootstrap(kcenon::common::di::bootstrapper_options options)
    : shutdownTimeout_(options.shutdown_timeout) {
    const bool wasInitialized = kcenon::common::di::unified_bootstrapper::is_initialized();
    auto res = kcenon::common::di::unified_bootstrapper::initialize(options);
    ownsLifecycle_ = (!wasInitialized && res.is_ok());
}

ServiceBootstrap::~ServiceBootstrap() {
    if (ownsLifecycle_ && kcenon::common::di::unified_bootstrapper::is_initialized()) {
        (void)kcenon::common::di::unified_bootstrapper::shutdown(shutdownTimeout_);
    }
}

bool ServiceBootstrap::shutdownRequested() const noexcept {
    return kcenon::common::di::unified_bootstrapper::is_shutdown_requested();
}

void ServiceBootstrap::waitForShutdown() const {
    using namespace std::chrono_literals;
    while (!kcenon::common::di::unified_bootstrapper::is_shutdown_requested()) {
        std::this_thread::sleep_for(100ms);
    }
}

void ServiceBootstrap::requestShutdown(bool triggerShutdown) {
    kcenon::common::di::unified_bootstrapper::request_shutdown(triggerShutdown);
}

cgs::foundation::GameResult<void> ServiceBootstrap::registerShutdownHook(const std::string& name,
                                                                         ShutdownHook hook) {
    auto res =
        kcenon::common::di::unified_bootstrapper::register_shutdown_hook(name, std::move(hook));
    if (res.is_err()) {
        return cgs::foundation::GameResult<void>::err(
            cgs::foundation::makeError(cgs::foundation::ErrorCode::Unknown, res.error().message));
    }
    return cgs::foundation::GameResult<void>::ok(std::monostate{});
}

cgs::foundation::GameResult<void> ServiceBootstrap::shutdown(std::chrono::milliseconds timeout) {
    if (!kcenon::common::di::unified_bootstrapper::is_initialized()) {
        return cgs::foundation::GameResult<void>::ok(std::monostate{});
    }
    auto res = kcenon::common::di::unified_bootstrapper::shutdown(timeout);
    ownsLifecycle_ = false;
    if (res.is_err()) {
        return cgs::foundation::GameResult<void>::err(
            cgs::foundation::makeError(cgs::foundation::ErrorCode::Unknown, res.error().message));
    }
    return cgs::foundation::GameResult<void>::ok(std::monostate{});
}

kcenon::common::di::service_container& ServiceBootstrap::services() {
    return kcenon::common::di::unified_bootstrapper::services();
}

// -- Config loading ----------------------------------------------------------

cgs::foundation::GameResult<void> loadConfig(cgs::foundation::ConfigManager& config,
                                             const std::filesystem::path& defaultPath) {
    std::filesystem::path configPath = defaultPath;

    const char* envPath = std::getenv("CGS_CONFIG_PATH");
    if (envPath != nullptr) {
        configPath = envPath;
    }

    return config.load(configPath);
}

// -- CLI argument parsing ----------------------------------------------------

std::filesystem::path parseConfigArg(int argc, char* argv[]) {
    auto parsed = kcenon::common::config::cli_config_parser::parse(argc, argv);
    if (parsed.is_ok() && !parsed.value().config_path.empty()) {
        return std::filesystem::path(parsed.value().config_path);
    }
    return {};
}

namespace {

std::optional<cgs::foundation::LogLevel> parseLogLevel(std::string_view raw) {
    std::string lower;
    lower.reserve(raw.size());
    for (char ch : raw) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    if (lower == "trace") {
        return cgs::foundation::LogLevel::Trace;
    }
    if (lower == "debug") {
        return cgs::foundation::LogLevel::Debug;
    }
    if (lower == "info") {
        return cgs::foundation::LogLevel::Info;
    }
    if (lower == "warn" || lower == "warning") {
        return cgs::foundation::LogLevel::Warning;
    }
    if (lower == "error" || lower == "err") {
        return cgs::foundation::LogLevel::Error;
    }
    if (lower == "critical" || lower == "fatal") {
        return cgs::foundation::LogLevel::Critical;
    }
    if (lower == "off" || lower == "none") {
        return cgs::foundation::LogLevel::Off;
    }
    return std::nullopt;
}

}  // namespace

void applyLogLevelFromConfig(const cgs::foundation::ConfigManager& config, std::string_view key) {
    auto levelStr = config.get<std::string>(key);
    if (levelStr.is_err()) {
        return;
    }
    auto parsed = parseLogLevel(levelStr.value());
    if (!parsed.has_value()) {
        return;
    }
    auto& logger = cgs::foundation::GameLogger::instance();
    for (std::size_t i = 0; i < cgs::foundation::kLogCategoryCount; ++i) {
        logger.setCategoryLevel(static_cast<cgs::foundation::LogCategory>(i), *parsed);
    }
}

bool enableLiveConfigWatch(cgs::foundation::ConfigManager& config, ServiceBootstrap& bootstrap) {
    applyLogLevelFromConfig(config, "logging.level");
    applyLogLevelFromConfig(config, "logger.level");

    auto onLogChange = [&config](std::string_view key) {
        applyLogLevelFromConfig(config, key);
        cgs::foundation::GameMetrics::instance().incrementCounter("cgs_config_reloads_total", 1);
    };
    config.watch("logging.level", onLogChange);
    config.watch("logger.level", onLogChange);

    if (config.startWatching().is_err()) {
        return false;
    }

    (void)bootstrap.registerShutdownHook(
        "config_watch_stop", [&config](std::chrono::milliseconds) { config.stopWatching(); });
    return true;
}

}  // namespace cgs::service
