// examples/01_result_errors.cpp
//
// Tutorial: Result<T> and error handling (kcenon::common::Result<T>)
// See: docs/tutorial_result_errors.dox
//
// This example walks through the kcenon::common::Result<T> pattern used
// throughout common_game_server v2.0.0 to replace exceptions with explicit,
// type-safe error propagation and monadic chaining.

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_result.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

using cgs::foundation::ErrorCode;
using cgs::foundation::errorCode;
using cgs::foundation::errorSubsystem;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;

// ─── Domain types ──────────────────────────────────────────────────────────

struct ServerConfig {
    std::string bindAddress;
    std::uint16_t port = 0;
    std::uint32_t maxConnections = 0;
};

// ─── Stage 1: "read" a configuration buffer ────────────────────────────────

GameResult<std::string> ReadConfig(std::string_view name) {
    if (name == "server") {
        return GameResult<std::string>::ok("bind=0.0.0.0\nport=8080\nmax_connections=10000\n");
    }
    if (name == "missing-port") {
        return GameResult<std::string>::ok("bind=127.0.0.1\nmax_connections=100\n");
    }
    return GameResult<std::string>::err(
        makeError(ErrorCode::ConfigLoadFailed, "config source not found: " + std::string(name)));
}

// ─── Stage 2: parse key=value lines into ServerConfig ──────────────────────

GameResult<ServerConfig> ParseConfig(const std::string& raw) {
    ServerConfig cfg;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const auto lineEnd = raw.find('\n', pos);
        const auto line = raw.substr(pos, lineEnd - pos);
        pos = (lineEnd == std::string::npos) ? raw.size() : lineEnd + 1;
        if (line.empty()) {
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            return GameResult<ServerConfig>::err(
                makeError(ErrorCode::ConfigTypeMismatch, "malformed config line: " + line));
        }
        const auto key = line.substr(0, eq);
        const auto value = line.substr(eq + 1);
        if (key == "bind") {
            cfg.bindAddress = value;
        } else if (key == "port") {
            cfg.port = static_cast<std::uint16_t>(std::stoi(value));
        } else if (key == "max_connections") {
            cfg.maxConnections = static_cast<std::uint32_t>(std::stoul(value));
        } else {
            return GameResult<ServerConfig>::err(
                makeError(ErrorCode::ConfigKeyNotFound, "unknown key: " + key));
        }
    }
    return GameResult<ServerConfig>::ok(cfg);
}

// ─── Stage 3: validate parsed values ───────────────────────────────────────

GameResult<ServerConfig> ValidateConfig(ServerConfig cfg) {
    if (cfg.bindAddress.empty()) {
        return GameResult<ServerConfig>::err(
            makeError(ErrorCode::InvalidArgument, "bind address is required"));
    }
    if (cfg.port == 0) {
        return GameResult<ServerConfig>::err(
            makeError(ErrorCode::InvalidArgument, "port must be non-zero"));
    }
    if (cfg.maxConnections == 0) {
        return GameResult<ServerConfig>::err(
            makeError(ErrorCode::InvalidArgument, "max_connections must be non-zero"));
    }
    return GameResult<ServerConfig>::ok(std::move(cfg));
}

// ─── Orchestration: chain the 3 stages via kcenon::common::Result::and_then ─

GameResult<ServerConfig> LoadAndValidate(std::string_view name) {
    return ReadConfig(name)
        .and_then([](const std::string& raw) { return ParseConfig(raw); })
        .and_then([](ServerConfig cfg) { return ValidateConfig(std::move(cfg)); });
}

// ─── Reporting helper ──────────────────────────────────────────────────────

void Report(std::string_view label, const GameResult<ServerConfig>& result) {
    std::cout << "[" << label << "] ";
    if (result.is_ok()) {
        const auto& cfg = result.value();
        std::cout << "ok: " << cfg.bindAddress << ":" << cfg.port << " (max " << cfg.maxConnections
                  << " connections)\n";
    } else {
        const auto& err = result.error();
        std::cout << "error [" << errorSubsystem(errorCode(err)) << "/" << err.code
                  << "]: " << err.message << "\n";
    }
}

// ─── main ──────────────────────────────────────────────────────────────────

int main() {
    Report("server", LoadAndValidate("server"));
    Report("missing-port", LoadAndValidate("missing-port"));
    Report("absent", LoadAndValidate("absent"));

    const auto fallback = GameResult<std::string>::err(makeError(ErrorCode::NotFound, "no key"))
                              .value_or("(default)");
    std::cout << "[fallback] " << fallback << "\n";

    return EXIT_SUCCESS;
}
