#pragma once

/// @file auth_grpc.hpp
/// @brief gRPC server and client adapters for cgs.auth.v1.AuthService.

#include "cgs/foundation/game_result.hpp"
#include "cgs/service/auth_types.hpp"
#include "cgs/service/service_rpc.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace cgs::service {

class AuthServer;

/// Exposes an AuthServer instance over gRPC (HTTP/2 + TLS).
///
/// Registers:
/// - `/cgs.auth.v1.AuthService/RegisterUser`
/// - `/cgs.auth.v1.AuthService/Login`
/// - `/cgs.auth.v1.AuthService/ValidateToken`
/// - `/cgs.auth.v1.AuthService/RefreshToken`
/// - `/cgs.auth.v1.AuthService/Logout`
class AuthGrpcServer {
public:
    static constexpr std::string_view kServiceName = "cgs.auth.v1.AuthService";

    AuthGrpcServer(std::shared_ptr<AuthServer> authServer, ServiceRpcServerConfig rpcConfig = {});
    ~AuthGrpcServer();

    AuthGrpcServer(const AuthGrpcServer&) = delete;
    AuthGrpcServer& operator=(const AuthGrpcServer&) = delete;

    [[nodiscard]] cgs::foundation::GameResult<void> start();
    void stop();

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] uint16_t boundPort() const noexcept;
    [[nodiscard]] const std::string& activeCertPath() const noexcept;
    void setServing(bool serving);
    [[nodiscard]] uint64_t requestCount() const noexcept;
    [[nodiscard]] uint64_t tracedRequestCount() const noexcept;

private:
    std::shared_ptr<AuthServer> authServer_;
    ServiceRpcServer rpcServer_;
};

/// Persistent multiplexed gRPC client for cgs.auth.v1.AuthService.
class AuthGrpcClient {
public:
    explicit AuthGrpcClient(ServiceRpcClientConfig rpcConfig);
    ~AuthGrpcClient();

    AuthGrpcClient(const AuthGrpcClient&) = delete;
    AuthGrpcClient& operator=(const AuthGrpcClient&) = delete;

    [[nodiscard]] cgs::foundation::GameResult<void> connect();
    void disconnect();
    [[nodiscard]] bool isConnected() const noexcept;
    [[nodiscard]] cgs::foundation::GameResult<bool> checkHealth() const;

    [[nodiscard]] cgs::foundation::GameResult<UserRecord> registerUser(
        const UserCredentials& credentials);

    [[nodiscard]] cgs::foundation::GameResult<TokenPair> login(std::string_view username,
                                                               std::string_view password,
                                                               const std::string& clientIp);

    [[nodiscard]] cgs::foundation::GameResult<TokenClaims> validateToken(
        std::string_view accessToken);

    [[nodiscard]] cgs::foundation::GameResult<TokenPair> refreshToken(
        std::string_view refreshToken);

    [[nodiscard]] cgs::foundation::GameResult<void> logout(std::string_view refreshToken);

private:
    ServiceRpcClient rpcClient_;
};

}  // namespace cgs::service
