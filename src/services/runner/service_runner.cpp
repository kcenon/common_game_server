/// @file service_runner.cpp
/// @brief Shared service entry-point utilities backed by kcenon::common 2.0.0.

#include "cgs/service/service_runner.hpp"

#include <cstdlib>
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

}  // namespace cgs::service
