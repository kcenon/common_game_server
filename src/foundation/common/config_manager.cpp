#include "cgs/foundation/config_manager.hpp"

#include <cerrno>
#include <cstring>
#include <fstream>
#include <kcenon/common/config/config_watcher.h>
#include <sstream>

namespace cgs::foundation {

namespace {

void flattenNode(const std::string& prefix,
                 const YAML::Node& node,
                 std::unordered_map<std::string, YAML::Node>& out) {
    if (node.IsMap()) {
        for (auto it = node.begin(); it != node.end(); ++it) {
            auto childKey = it->first.as<std::string>();
            auto fullKey = prefix.empty() ? childKey : prefix + "." + childKey;
            flattenNode(fullKey, it->second, out);
        }
    } else if (!prefix.empty()) {
        out[prefix] = YAML::Clone(node);
    }
}

struct ParsedConfigData {
    std::unordered_map<std::string, YAML::Node> entries;
    kcenon::common::config::unified_config unified;
};

GameResult<ParsedConfigData> parseConfigFile(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file.is_open()) {
        return GameResult<ParsedConfigData>::err(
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
        return GameResult<ParsedConfigData>::err(
            makeError(ErrorCode::ConfigLoadFailed, std::string("YAML parse error: ") + e.what()));
    } catch (const YAML::Exception& e) {
        return GameResult<ParsedConfigData>::err(
            makeError(ErrorCode::ConfigLoadFailed, std::string("YAML error: ") + e.what()));
    }

    auto unified = kcenon::common::config::config_loader::load_from_string(expanded);

    ParsedConfigData data;
    if (!root.IsNull()) {
        flattenNode("", root, data.entries);
    }
    data.unified = unified.is_ok() ? std::move(unified).value()
                                   : kcenon::common::config::config_loader::defaults();
    return GameResult<ParsedConfigData>::ok(std::move(data));
}

}  // namespace

ConfigManager::ConfigManager()
    : unifiedConfig_(kcenon::common::config::config_loader::defaults()) {}

ConfigManager::~ConfigManager() {
    stopWatching();
}

GameResult<void> ConfigManager::load(const std::filesystem::path& path) {
    auto parsed = parseConfigFile(path);
    if (parsed.is_err()) {
        return GameResult<void>::err(parsed.error());
    }

    std::lock_guard lock(mutex_);
    loadedPath_ = path;
    entries_ = std::move(parsed.value().entries);
    unifiedConfig_ = std::move(parsed.value().unified);
    return GameResult<void>::ok(std::monostate{});
}

GameResult<void> ConfigManager::reload() {
    std::filesystem::path pathCopy;
    {
        std::lock_guard lock(mutex_);
        if (loadedPath_.empty()) {
            return GameResult<void>::err(
                makeError(ErrorCode::ConfigLoadFailed, "no config file loaded to reload"));
        }
        pathCopy = loadedPath_;
    }

    auto parsed = parseConfigFile(pathCopy);
    if (parsed.is_err()) {
        return GameResult<void>::err(parsed.error());
    }

    std::vector<std::string> changedKeys;
    {
        std::lock_guard lock(mutex_);
        auto& nextEntries = parsed.value().entries;
        for (const auto& [key, nextNode] : nextEntries) {
            auto oldIt = entries_.find(key);
            if (oldIt == entries_.end() || YAML::Dump(oldIt->second) != YAML::Dump(nextNode)) {
                changedKeys.push_back(key);
            }
        }
        for (const auto& [key, _] : entries_) {
            if (nextEntries.find(key) == nextEntries.end()) {
                changedKeys.push_back(key);
            }
        }
        entries_ = std::move(nextEntries);
        unifiedConfig_ = std::move(parsed.value().unified);
    }

    for (const auto& key : changedKeys) {
        notifyWatchers(key);
    }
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

std::vector<std::string> ConfigManager::keysWithPrefix(std::string_view prefix) const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> matches;
    for (const auto& [k, _] : entries_) {
        if (k.starts_with(prefix)) {
            matches.push_back(k);
        }
    }
    return matches;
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
    watcher->on_change(
        [this](const kcenon::common::config::unified_config& /*oldCfg*/,
               const kcenon::common::config::unified_config& /*newCfg*/) { (void)reload(); });
    // Fallback when common_system lacks YAML support and routes reloads via on_error:
    watcher->on_error([this](const std::string& /*err*/) { (void)reload(); });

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
    flattenNode(prefix, node, entries_);
}

void ConfigManager::notifyWatchers(std::string_view key) {
    std::vector<ConfigWatchCallback> callbacks;
    {
        std::lock_guard lock(mutex_);
        auto it = watchers_.find(std::string(key));
        if (it != watchers_.end()) {
            callbacks = it->second;
        }
        for (const auto& [pattern, cbs] : watchers_) {
            if (pattern.size() > 1 && pattern.back() == '*') {
                std::string_view prefix(pattern.data(), pattern.size() - 1);
                if (key.starts_with(prefix)) {
                    callbacks.insert(callbacks.end(), cbs.begin(), cbs.end());
                }
            }
        }
    }
    for (auto& cb : callbacks) {
        cb(key);
    }
}

}  // namespace cgs::foundation
