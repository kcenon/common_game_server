#pragma once

/// @file auth_http_adapter.hpp
/// @brief Optional public HTTP/HTTPS JSON auth endpoint adapter backed by
///        kcenon::network::core::http_server (`/auth/register`, `/auth/login`,
///        `/auth/refresh`, `/auth/validate`).

#include "cgs/foundation/game_result.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace cgs::service {

class AuthServer;

/// Configuration for the optional public HTTP/HTTPS JSON Auth adapter.
struct AuthHttpConfig {
    bool enabled = false;
    std::string bindAddress = "0.0.0.0";
    uint16_t port = 9081;
    bool useTls = false;
    std::string certPath;
    std::string keyPath;
    std::string caPath;
};

/// Exposes REST/JSON auth endpoints backed by AuthServer when explicitly
/// enabled via `auth.http.enabled: true`.
class AuthHttpAdapter {
public:
    AuthHttpAdapter(std::shared_ptr<AuthServer> authServer, AuthHttpConfig config = {});
    ~AuthHttpAdapter();

    AuthHttpAdapter(const AuthHttpAdapter&) = delete;
    AuthHttpAdapter& operator=(const AuthHttpAdapter&) = delete;

    [[nodiscard]] cgs::foundation::GameResult<void> start();
    void stop();

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] uint16_t boundPort() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cgs::service
