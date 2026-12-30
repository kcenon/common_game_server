#pragma once

/// @file dbproxy_grpc.hpp
/// @brief gRPC server and client adapters for cgs.dbproxy.v1.DBProxyService.

#include "cgs/foundation/game_database.hpp"
#include "cgs/foundation/game_result.hpp"
#include "cgs/service/dbproxy_types.hpp"
#include "cgs/service/service_rpc.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace cgs::service {

class DBProxyServer;

/// Exposes a DBProxyServer instance over gRPC (HTTP/2 + TLS).
///
/// Registers:
/// - `/cgs.dbproxy.v1.DBProxyService/Query`
/// - `/cgs.dbproxy.v1.DBProxyService/Execute`
/// - `/cgs.dbproxy.v1.DBProxyService/InvalidateCache`
/// - `/cgs.dbproxy.v1.DBProxyService/GetPoolStats`
class DBProxyGrpcServer {
public:
    static constexpr std::string_view kServiceName = "cgs.dbproxy.v1.DBProxyService";

    DBProxyGrpcServer(std::shared_ptr<DBProxyServer> dbproxyServer,
                      ServiceRpcServerConfig rpcConfig = {});
    ~DBProxyGrpcServer();

    DBProxyGrpcServer(const DBProxyGrpcServer&) = delete;
    DBProxyGrpcServer& operator=(const DBProxyGrpcServer&) = delete;

    [[nodiscard]] cgs::foundation::GameResult<void> start();
    void stop();

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] uint16_t boundPort() const noexcept;
    [[nodiscard]] const std::string& activeCertPath() const noexcept;
    void setServing(bool serving);
    [[nodiscard]] uint64_t requestCount() const noexcept;
    [[nodiscard]] uint64_t tracedRequestCount() const noexcept;

private:
    std::shared_ptr<DBProxyServer> dbproxyServer_;
    ServiceRpcServer rpcServer_;
};

/// Persistent multiplexed gRPC client for cgs.dbproxy.v1.DBProxyService.
class DBProxyGrpcClient {
public:
    explicit DBProxyGrpcClient(ServiceRpcClientConfig rpcConfig);
    ~DBProxyGrpcClient();

    DBProxyGrpcClient(const DBProxyGrpcClient&) = delete;
    DBProxyGrpcClient& operator=(const DBProxyGrpcClient&) = delete;

    [[nodiscard]] cgs::foundation::GameResult<void> connect();
    void disconnect();
    [[nodiscard]] bool isConnected() const noexcept;
    [[nodiscard]] cgs::foundation::GameResult<bool> checkHealth() const;
    [[nodiscard]] std::size_t refreshEndpointHealth();
    [[nodiscard]] RpcCircuitState circuitState() const noexcept;

    [[nodiscard]] cgs::foundation::GameResult<cgs::foundation::QueryResult> query(
        std::string_view sql);

    [[nodiscard]] cgs::foundation::GameResult<uint64_t> execute(std::string_view sql);

    [[nodiscard]] cgs::foundation::GameResult<std::size_t> invalidateCache(
        std::string_view tableName);

    [[nodiscard]] cgs::foundation::GameResult<PoolStats> getPoolStats();

private:
    ServiceRpcClient rpcClient_;
};

}  // namespace cgs::service
