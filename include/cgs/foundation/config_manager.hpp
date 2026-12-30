#pragma once

/// @file config_manager.hpp
/// @brief Configuration management integrating kcenon::common::config with
///        game-domain dotted-key YAML access and watch support.

#include "cgs/foundation/game_result.hpp"

#include <filesystem>
#include <functional>
#include <kcenon/common/config/config_loader.h>
#include <kcenon/common/config/unified_config.h>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <yaml-cpp/yaml.h>

namespace kcenon::common::config {
class config_watcher;
}  // namespace kcenon::common::config

namespace cgs::foundation {

/// Callback invoked when a watched configuration key changes.
using ConfigWatchCallback = std::function<void(std::string_view key)>;

/// Configuration manager integrating kcenon::common::config::unified_config,
/// environment-variable expansion via config_loader::expand_env_vars, optional
/// hot-reload via config_watcher, and dotted-key access for game-domain keys.
class ConfigManager {
public:
    ConfigManager();
    ~ConfigManager();

    ConfigManager(const ConfigManager&) = delete;
    ConfigManager& operator=(const ConfigManager&) = delete;

    /// Load configuration from a YAML file.
    /// Applies ${VAR} environment substitution via kcenon::common::config::config_loader,
    /// populates unifiedConfig() for ecosystem sections, and flattens game-domain keys.
    GameResult<void> load(const std::filesystem::path& path);

    /// Reload configuration from the last loaded YAML file path and invoke
    /// registered watch callbacks for every added, removed, or modified key.
    GameResult<void> reload();

    /// Retrieve a typed value by dotted key (e.g., "server.port").
    template <typename T>
    GameResult<T> get(std::string_view key) const;

    /// Set a value by dotted key and notify registered watchers.
    template <typename T>
    void set(std::string_view key, const T& value);

    /// Register a callback that fires when the given key changes via set().
    void watch(std::string_view key, ConfigWatchCallback callback);

    /// Check if a key exists in the current configuration.
    [[nodiscard]] bool hasKey(std::string_view key) const;

    /// Return all flattened dotted keys matching the given prefix.
    [[nodiscard]] std::vector<std::string> keysWithPrefix(std::string_view prefix) const;

    /// Access the kcenon::common unified ecosystem configuration snapshot.
    [[nodiscard]] kcenon::common::config::unified_config unifiedConfig() const;

    /// Start OS-native hot-reload watching on the last loaded configuration file
    /// via kcenon::common::config::config_watcher.
    GameResult<void> startWatching();

    /// Stop file-system hot-reload watching if active.
    void stopWatching();

    /// Check whether hot-reload file watching is currently active.
    [[nodiscard]] bool isWatching() const noexcept;

private:
    void flatten(const std::string& prefix, const YAML::Node& node);
    void notifyWatchers(std::string_view key);

    mutable std::mutex mutex_;
    std::filesystem::path loadedPath_;
    kcenon::common::config::unified_config unifiedConfig_;
    std::unique_ptr<kcenon::common::config::config_watcher> watcher_;
    std::unordered_map<std::string, YAML::Node> entries_;
    std::unordered_map<std::string, std::vector<ConfigWatchCallback>> watchers_;
};

// --- Template implementations ---

template <typename T>
GameResult<T> ConfigManager::get(std::string_view key) const {
    std::lock_guard lock(mutex_);
    auto it = entries_.find(std::string(key));
    if (it == entries_.end()) {
        return GameResult<T>::err(
            makeError(ErrorCode::ConfigKeyNotFound,
                      std::string("config key not found: ") + std::string(key)));
    }
    try {
        return GameResult<T>::ok(it->second.as<T>());
    } catch (const YAML::BadConversion&) {
        return GameResult<T>::err(
            makeError(ErrorCode::ConfigTypeMismatch,
                      std::string("type mismatch for key: ") + std::string(key)));
    }
}

template <typename T>
void ConfigManager::set(std::string_view key, const T& value) {
    {
        std::lock_guard lock(mutex_);
        entries_[std::string(key)] = YAML::Node(value);
    }
    notifyWatchers(key);
}

}  // namespace cgs::foundation
