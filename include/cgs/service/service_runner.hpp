#pragma once

/// @file service_runner.hpp
/// @brief Shared entry-point utilities backed by kcenon::common::di::unified_bootstrapper
///        and kcenon::common::config::cli_config_parser.

#include "cgs/foundation/config_manager.hpp"
#include "cgs/foundation/game_result.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <kcenon/common/config/cli_config_parser.h>
#include <kcenon/common/di/unified_bootstrapper.h>
#include <string>
#include <string_view>

namespace cgs::service {

/// Shutdown hook callback matching kcenon::common::di::shutdown_hook.
using ShutdownHook = kcenon::common::di::shutdown_hook;

/// RAII service bootstrap coordinator delegating signal handling (SIGINT/SIGTERM),
/// DI service container lifecycle, and LIFO graceful shutdown hooks directly to
/// kcenon::common::di::unified_bootstrapper.
class ServiceBootstrap {
public:
    explicit ServiceBootstrap(kcenon::common::di::bootstrapper_options options = {});
    ~ServiceBootstrap();

    ServiceBootstrap(const ServiceBootstrap&) = delete;
    ServiceBootstrap& operator=(const ServiceBootstrap&) = delete;

    /// Returns true once SIGINT/SIGTERM or requestShutdown() triggers shutdown.
    [[nodiscard]] bool shutdownRequested() const noexcept;

    /// Block the calling thread until shutdown is requested.
    void waitForShutdown() const;

    /// Programmatically request shutdown (e.g., from health check or test).
    void requestShutdown(bool triggerShutdown = false);

    /// Register a named shutdown hook with unified_bootstrapper.
    /// Note: unified_bootstrapper executes hooks in reverse (LIFO) registration order.
    [[nodiscard]] cgs::foundation::GameResult<void> registerShutdownHook(const std::string& name,
                                                                         ShutdownHook hook);

    /// Execute graceful shutdown immediately via unified_bootstrapper::shutdown().
    [[nodiscard]] cgs::foundation::GameResult<void> shutdown(
        std::chrono::milliseconds timeout = std::chrono::seconds(30));

    /// Access the unified DI service container.
    [[nodiscard]] kcenon::common::di::service_container& services();

private:
    std::chrono::milliseconds shutdownTimeout_;
    bool ownsLifecycle_ = false;
};

/// Load a YAML configuration file into the provided ConfigManager.
///
/// The config file path is resolved in order:
///   1. CGS_CONFIG_PATH environment variable (if set)
///   2. @p defaultPath parameter
[[nodiscard]] cgs::foundation::GameResult<void> loadConfig(
    cgs::foundation::ConfigManager& config, const std::filesystem::path& defaultPath);

/// Parse `--config <path>` or `--config=<path>` using kcenon::common::config::cli_config_parser.
[[nodiscard]] std::filesystem::path parseConfigArg(int argc, char* argv[]);

/// Apply the log level under `key` (default `"logging.level"`) to all GameLogger categories.
void applyLogLevelFromConfig(const cgs::foundation::ConfigManager& config,
                             std::string_view key = "logging.level");

/// Watch `logging.level` / `logger.level`, start OS file watching on `config`,
/// and register a LIFO shutdown hook on `bootstrap` to stop watching cleanly.
bool enableLiveConfigWatch(cgs::foundation::ConfigManager& config, ServiceBootstrap& bootstrap);

}  // namespace cgs::service
