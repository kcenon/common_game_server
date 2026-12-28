#include "cgs/foundation/config_manager.hpp"

#include <cerrno>
#include <cstring>
#include <fstream>
#include <kcenon/common/config/config_watcher.h>
#include <sstream>

namespace cgs::foundation {

ConfigManager::ConfigManager()
    : unifiedConfig_(kcenon::common::config::config_loader::defaults()) {}

ConfigManager::~ConfigManager() {
    stopWatching();
}

GameResult<void> ConfigManager::load(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file.is_open()) {
        return GameResult<void>::err(
            makeError(ErrorCode::ConfigLoadFailed, "failed to open config file: " + path.string()));
    }

    std::ostringstream buffer;
    buffer << file.rdbuf();
    const std::string expanded =
        kcenon::common::config::config_loader::expand_env_vars(buffer.str());

    YAML::Node root;
    try {
        root = YAML::Load(expanded);
    } catch (const YAML::ParserException& e) {
        return GameResult<void>::err(
            makeError(ErrorCode::ConfigLoadFailed, std::string("YAML parse error: ") + e.what()));
    } catch (const YAML::Exception& e) {
        return GameResult<void>::err(
            makeError(ErrorCode::ConfigLoadFailed, std::string("YAML error: ") + e.what()));
    }

    // Populate kcenon::common::config::unified_config when ecosystem sections are present.
    auto unified = kcenon::common::config::config_loader::load_from_string(expanded);

    std::lock_guard lock(mutex_);
    loadedPath_ = path;
    entries_.clear();
    if (!root.IsNull()) {
        flatten("", root);
    }
    unifiedConfig_ = unified.is_ok() ? std::move(unified).value()
                                     : kcenon::common::config::config_loader::defaults();
    return GameResult<void>::ok(std::monostate{});
}

void ConfigManager::watch(std::string_view key, ConfigWatchCallback callback) {
    std::lock_guard lock(mutex_);
    watchers_[std::string(key)].push_back(std::move(callback));
}

bool ConfigManager::hasKey(std::string_view key) const {
    std::lock_guard lock(mutex_);
    return entries_.count(std::string(key)) > 0;
}

kcenon::common::config::unified_config ConfigManager::unifiedConfig() const {
    std::lock_guard lock(mutex_);
    return unifiedConfig_;
}

GameResult<void> ConfigManager::startWatching() {
    std::filesystem::path pathCopy;
    {
        std::lock_guard lock(mutex_);
        if (loadedPath_.empty()) {
            return GameResult<void>::err(
                makeError(ErrorCode::ConfigLoadFailed, "no config file loaded to watch"));
        }
        if (watcher_ && watcher_->is_running()) {
            return GameResult<void>::ok(std::monostate{});
        }
        pathCopy = loadedPath_;
    }

    auto watcher = std::make_unique<kcenon::common::config::config_watcher>(pathCopy.string());
    watcher->on_change([this](const kcenon::common::config::unified_config& /*oldCfg*/,
                              const kcenon::common::config::unified_config& newCfg) {
        std::lock_guard lock(mutex_);
        unifiedConfig_ = newCfg;
    });

    auto res = watcher->start();
    if (res.is_err()) {
        return GameResult<void>::err(makeError(
            ErrorCode::ConfigLoadFailed, "failed to start config watcher: " + res.error().message));
    }

    std::lock_guard lock(mutex_);
    watcher_ = std::move(watcher);
    return GameResult<void>::ok(std::monostate{});
}

void ConfigManager::stopWatching() {
    std::unique_ptr<kcenon::common::config::config_watcher> localWatcher;
    {
        std::lock_guard lock(mutex_);
        localWatcher = std::move(watcher_);
    }
    if (localWatcher) {
        localWatcher->stop();
    }
}

bool ConfigManager::isWatching() const noexcept {
    std::lock_guard lock(mutex_);
    return watcher_ && watcher_->is_running();
}

void ConfigManager::flatten(const std::string& prefix, const YAML::Node& node) {
    if (node.IsMap()) {
        for (auto it = node.begin(); it != node.end(); ++it) {
            auto childKey = it->first.as<std::string>();
            auto fullKey = prefix.empty() ? childKey : prefix + "." + childKey;
            flatten(fullKey, it->second);
        }
    } else if (!prefix.empty()) {
        entries_[prefix] = YAML::Clone(node);
    }
}

void ConfigManager::notifyWatchers(std::string_view key) {
    std::vector<ConfigWatchCallback> callbacks;
    {
        std::lock_guard lock(mutex_);
        auto it = watchers_.find(std::string(key));
        if (it != watchers_.end()) {
            callbacks = it->second;
        }
    }
    for (auto& cb : callbacks) {
        cb(key);
    }
}

}  // namespace cgs::foundation
