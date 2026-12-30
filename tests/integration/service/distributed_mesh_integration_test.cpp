/// @file distributed_mesh_integration_test.cpp
/// @brief End-to-end integration test across all 5 microservices over live
///        gRPC (HTTP/2 + TLS) and client TCP/QUIC transports.
///
/// Spins up:
///   1. DBProxyServer (SQLite :memory:) + DBProxyGrpcServer
///   2. AuthServer (SQLite DatabaseUserRepository/DatabaseTokenStore) + AuthGrpcServer
///   3. LobbyServer + LobbyGrpcServer (with server-push streaming)
///   4. Two GameServer instances + two GameGrpcServer instances (`game-0`, `game-1`)
///   5. GatewayServer (backed by remote AuthGrpcClient) + GatewayNetworkRuntime
///      with sticky GameNodeRouter, live ServerTransfer migration, reverse push RPCs,
///      W3C traceparent propagation, and backpressure enforcement.

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_database.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/foundation/game_network_manager.hpp"
#include "cgs/service/auth_grpc.hpp"
#include "cgs/service/auth_http_adapter.hpp"
#include "cgs/service/auth_server.hpp"
#include "cgs/service/dbproxy_grpc.hpp"
#include "cgs/service/dbproxy_server.hpp"
#include "cgs/service/game_grpc.hpp"
#include "cgs/service/game_server.hpp"
#include "cgs/service/gateway_network_runtime.hpp"
#include "cgs/service/gateway_server.hpp"
#include "cgs/service/json_util.hpp"
#include "cgs/service/lobby_grpc.hpp"
#include "cgs/service/lobby_matchmaking_coordinator.hpp"
#include "cgs/service/lobby_server.hpp"
#include "cgs/service/persistence_manager.hpp"
#include "cgs/service/service_rpc.hpp"
#include "cgs/service/token_store.hpp"
#include "cgs/service/user_repository.hpp"

#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <future>
#include <kcenon/network/facade/http_facade.h>
#include <kcenon/network/facade/quic_facade.h>
#include <kcenon/network/facade/tcp_facade.h>
#include <kcenon/network/interfaces/connection_observer.h>
#include <kcenon/network/interfaces/i_protocol_client.h>
#include <kcenon/network/transport_security.h>
#include <memory>
#include <mutex>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace cgs::foundation;
using namespace cgs::service;

namespace {

constexpr auto kTimeout = std::chrono::seconds(5);

class MeshClient {
public:
    ~MeshClient() { close(); }

    bool connectTcp(uint16_t port) {
        using namespace kcenon::network;
        facade::tcp_facade::client_config cfg{};
        cfg.host = "127.0.0.1";
        cfg.port = port;
        cfg.client_id = "mesh-tcp-client";
        cfg.auto_start = false;
        auto res = facade::tcp_facade::create_client(cfg);
        if (res.is_err()) {
            return false;
        }
        client_ = res.value();

        auto adapter = std::make_shared<interfaces::callback_adapter>();
        adapter
            ->on_connected([this]() {
                connected_.store(true);
                std::call_once(connOnce_, [this] { connPromise_.set_value(); });
            })
            .on_receive([this](std::span<const uint8_t> data) { onBytes(data); })
            .on_disconnected([this](std::optional<std::string_view>) { connected_.store(false); })
            .on_error([](std::error_code) {});
        client_->set_observer(adapter);

        if (client_->start("127.0.0.1", port).is_err()) {
            return false;
        }
        if (client_->is_connected()) {
            connected_.store(true);
            return true;
        }
        return connFuture_.wait_for(kTimeout) == std::future_status::ready;
    }

    bool connectQuic(uint16_t port, const std::string& caPath) {
        using namespace kcenon::network;
        facade::quic_facade::client_config cfg{};
        cfg.client_id = "mesh-quic-client";
        cfg.host = "127.0.0.1";
        cfg.port = port;
        cfg.timeout = kTimeout;
        tls_policy_config pol{};
        pol.ca_bundle_path = caPath;
        pol.server_name = "localhost";
        cfg.security = transport_security::tls_strict(pol);
        auto res = facade::quic_facade::create_client(cfg);
        if (res.is_err()) {
            return false;
        }
        client_ = res.value();
        client_->set_connected_callback([this]() { connected_.store(true); });
        client_->set_receive_callback([this](const std::vector<uint8_t>& data) {
            onBytes(std::span<const uint8_t>(data.data(), data.size()));
        });
        if (client_->start("127.0.0.1", port).is_err()) {
            return false;
        }
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (client_->is_connected() || connected_.load()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return client_->is_connected();
    }

    bool send(uint16_t opcode, const std::vector<uint8_t>& payload) {
        if (!client_) {
            return false;
        }
        NetworkMessage msg;
        msg.opcode = opcode;
        msg.payload = payload;
        return client_->send(msg.serialize()).is_ok();
    }

    bool sendString(uint16_t opcode, const std::string& text) {
        return send(opcode, std::vector<uint8_t>(text.begin(), text.end()));
    }

    std::optional<NetworkMessage> waitForMessage(std::chrono::milliseconds timeout = kTimeout) {
        std::unique_lock<std::mutex> lock(rxMu_);
        if (rxCv_.wait_for(lock, timeout, [this] { return !frames_.empty(); })) {
            auto msg = std::move(frames_.front());
            frames_.erase(frames_.begin());
            return msg;
        }
        return std::nullopt;
    }

    std::optional<NetworkMessage> waitForOpcode(uint16_t opcode,
                                                std::chrono::milliseconds timeout = kTimeout) {
        std::unique_lock<std::mutex> lock(rxMu_);
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (true) {
            for (auto it = frames_.begin(); it != frames_.end(); ++it) {
                if (it->opcode == opcode) {
                    auto msg = std::move(*it);
                    frames_.erase(it);
                    return msg;
                }
            }
            if (rxCv_.wait_until(lock, deadline) == std::cv_status::timeout) {
                break;
            }
        }
        return std::nullopt;
    }

    bool isConnected() const noexcept { return connected_.load(); }

    void close() {
        if (client_) {
            (void)client_->stop();
            client_.reset();
        }
    }

private:
    void onBytes(std::span<const uint8_t> data) {
        std::lock_guard<std::mutex> lock(rxMu_);
        rxBuf_.insert(rxBuf_.end(), data.begin(), data.end());
        std::size_t off = 0;
        while (rxBuf_.size() - off >= 6) {
            const uint8_t* p = rxBuf_.data() + off;
            const uint32_t totalLen =
                (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
            if (totalLen < 6 || rxBuf_.size() - off < totalLen) {
                break;
            }
            if (auto msg = NetworkMessage::deserialize(p, totalLen); msg.has_value()) {
                frames_.push_back(std::move(*msg));
            }
            off += totalLen;
        }
        if (off > 0) {
            rxBuf_.erase(rxBuf_.begin(), rxBuf_.begin() + static_cast<std::ptrdiff_t>(off));
        }
        if (!frames_.empty()) {
            rxCv_.notify_all();
        }
    }

    std::shared_ptr<kcenon::network::interfaces::i_protocol_client> client_;
    std::atomic<bool> connected_{false};
    std::promise<void> connPromise_;
    std::future<void> connFuture_{connPromise_.get_future()};
    std::once_flag connOnce_;

    std::mutex rxMu_;
    std::condition_variable rxCv_;
    std::vector<uint8_t> rxBuf_;
    std::vector<NetworkMessage> frames_;
};

ServiceRpcServerConfig makeServerRpcCfg(const EphemeralTlsCerts& certs) {
    ServiceRpcServerConfig cfg;
    cfg.bindAddress = "127.0.0.1";
    cfg.port = 0;
    cfg.tls.certPath = certs.certPath;
    cfg.tls.keyPath = certs.keyPath;
    cfg.tls.autoGenerateSelfSigned = false;
    return cfg;
}

ServiceRpcClientConfig makeClientRpcCfg(
    const std::string& clientId,
    std::vector<RpcEndpoint> endpoints,
    const EphemeralTlsCerts& certs,
    RpcLoadBalancePolicy lb = RpcLoadBalancePolicy::RoundRobin) {
    ServiceRpcClientConfig cfg;
    cfg.clientId = clientId;
    cfg.endpoints = std::move(endpoints);
    cfg.tls.caPath = certs.certPath;
    cfg.tls.serverName = "localhost";
    cfg.lbPolicy = lb;
    cfg.timeout = std::chrono::milliseconds(5000);
    return cfg;
}

}  // namespace

TEST(DistributedMeshIntegrationTest, ParseRpcEndpointVariants) {
    auto a = parseRpcEndpoint("auth.cgs-system.svc.cluster.local:9001");
    ASSERT_TRUE(a.has_value());
    EXPECT_EQ(a->host, "auth.cgs-system.svc.cluster.local");
    EXPECT_EQ(a->port, 9001u);

    auto b = parseRpcEndpoint("https://127.0.0.1:9010/");
    ASSERT_TRUE(b.has_value());
    EXPECT_EQ(b->host, "127.0.0.1");
    EXPECT_EQ(b->port, 9010u);

    auto c = parseRpcEndpoint("[::1]:9002");
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ(c->host, "::1");
    EXPECT_EQ(c->port, 9002u);

    EXPECT_FALSE(parseRpcEndpoint("").has_value());
    EXPECT_FALSE(parseRpcEndpoint("no-port").has_value());
    EXPECT_FALSE(parseRpcEndpoint("host:0").has_value());
}

TEST(DistributedMeshIntegrationTest, FullFiveServiceClusterEndToEnd) {
    GameMetrics::instance().reset();

    auto certsRes = generateSelfSignedTlsCerts("mesh_cluster");
    ASSERT_TRUE(certsRes.is_ok()) << certsRes.error().message;
    const auto& certs = certsRes.value();

    // ── 1. DBProxy (SQLite :memory:) + gRPC ──────────────────────────────
    DBProxyConfig dbProxyCfg;
    dbProxyCfg.primary.connectionString = ":memory:";
    dbProxyCfg.primary.dbType = DatabaseType::SQLite;
    dbProxyCfg.primary.minConnections = 1;
    dbProxyCfg.primary.maxConnections = 1;
    dbProxyCfg.cache.enabled = true;

    auto dbProxyServer = std::make_shared<DBProxyServer>(dbProxyCfg);
    ASSERT_TRUE(dbProxyServer->start().is_ok());

    DBProxyGrpcServer dbRpc(dbProxyServer, makeServerRpcCfg(certs));
    ASSERT_TRUE(dbRpc.start().is_ok());
    ASSERT_GT(dbRpc.boundPort(), 0u);

    DBProxyGrpcClient dbClient(
        makeClientRpcCfg("mesh-db-cli", {{"127.0.0.1", dbRpc.boundPort()}}, certs));
    ASSERT_TRUE(dbClient.connect().is_ok());
    auto dbHealth = dbClient.checkHealth();
    ASSERT_TRUE(dbHealth.is_ok());
    EXPECT_TRUE(dbHealth.value());

    ASSERT_TRUE(dbClient.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT)").is_ok());
    ASSERT_TRUE(dbClient.execute("INSERT INTO items (id, name) VALUES (1, 'Excalibur')").is_ok());
    auto qRes = dbClient.query("SELECT id, name FROM items WHERE id = 1");
    ASSERT_TRUE(qRes.is_ok()) << qRes.error().message;
    ASSERT_EQ(qRes.value().size(), 1u);
    EXPECT_EQ(std::get<std::string>(qRes.value()[0].at("name")), "Excalibur");

    // Second query hits cache; then invalidate and inspect pool stats.
    ASSERT_TRUE(dbClient.query("SELECT id, name FROM items WHERE id = 1").is_ok());
    auto statsRes = dbClient.getPoolStats();
    ASSERT_TRUE(statsRes.is_ok());
    EXPECT_GT(statsRes.value().cacheEntries, 0u);
    auto invRes = dbClient.invalidateCache("items");
    ASSERT_TRUE(invRes.is_ok());
    EXPECT_GE(invRes.value(), 1u);

    // ── 2. Auth (SQLite persistent stores) + gRPC ──────────────────────────
    auto authDb = std::make_shared<GameDatabase>();
    DatabaseConfig authDbCfg;
    authDbCfg.connectionString = ":memory:";
    authDbCfg.dbType = DatabaseType::SQLite;
    authDbCfg.minConnections = 1;
    authDbCfg.maxConnections = 1;
    ASSERT_TRUE(authDb->connect(authDbCfg).is_ok());

    auto userRepo = std::make_shared<DatabaseUserRepository>(authDb);
    ASSERT_TRUE(userRepo->initializeSchema().is_ok());
    auto tokenStore = std::make_shared<DatabaseTokenStore>(authDb);
    ASSERT_TRUE(tokenStore->initializeSchema().is_ok());

    AuthConfig authCfg;
    authCfg.signingKey = std::string(32, 'k');
    auto authServer = std::make_shared<AuthServer>(authCfg, userRepo, tokenStore);

    AuthGrpcServer authRpc(authServer, makeServerRpcCfg(certs));
    ASSERT_TRUE(authRpc.start().is_ok());
    ASSERT_GT(authRpc.boundPort(), 0u);

    auto authClient = std::make_shared<AuthGrpcClient>(
        makeClientRpcCfg("mesh-auth-cli", {{"127.0.0.1", authRpc.boundPort()}}, certs));
    ASSERT_TRUE(authClient->connect().is_ok());
    auto authHealth = authClient->checkHealth();
    ASSERT_TRUE(authHealth.is_ok());
    EXPECT_TRUE(authHealth.value());

    const std::string testInput = std::string(6, 'a') + "A1!";
    const std::string badInput = testInput + "x";

    UserCredentials creds;
    creds.username = "mesh_hero";
    creds.email = "mesh_hero@example.com";
    creds.password = testInput;
    auto regRes = authClient->registerUser(creds);
    ASSERT_TRUE(regRes.is_ok()) << regRes.error().message;
    const uint64_t heroUserId = regRes.value().id;
    ASSERT_GT(heroUserId, 0u);

    // Verify exact CGS negative ErrorCode preservation over gRPC trailers.
    auto badLogin = authClient->login("mesh_hero", badInput, "127.0.0.1");
    ASSERT_TRUE(badLogin.is_err());
    EXPECT_EQ(errorCode(badLogin.error()), ErrorCode::InvalidCredentials);

    auto loginRes = authClient->login("mesh_hero", testInput, "127.0.0.1");
    ASSERT_TRUE(loginRes.is_ok()) << loginRes.error().message;
    const std::string accessToken = loginRes.value().accessToken;
    const std::string refreshToken = loginRes.value().refreshToken;

    auto claimsRes = authClient->validateToken(accessToken);
    ASSERT_TRUE(claimsRes.is_ok());
    EXPECT_EQ(claimsRes.value().username, "mesh_hero");

    // ── 3. Lobby + gRPC ────────────────────────────────────────────────────
    LobbyConfig lobbyCfg;
    auto lobbyServer = std::make_shared<LobbyServer>(lobbyCfg);
    ASSERT_TRUE(lobbyServer->start().is_ok());

    LobbyGrpcServer lobbyRpc(lobbyServer, makeServerRpcCfg(certs));
    ASSERT_TRUE(lobbyRpc.start().is_ok());
    ASSERT_GT(lobbyRpc.boundPort(), 0u);

    auto lobbyClient = std::make_shared<LobbyGrpcClient>(
        makeClientRpcCfg("mesh-lobby-cli", {{"127.0.0.1", lobbyRpc.boundPort()}}, certs));
    ASSERT_TRUE(lobbyClient->connect().is_ok());
    auto lobbyHealth = lobbyClient->checkHealth();
    ASSERT_TRUE(lobbyHealth.is_ok());
    EXPECT_TRUE(lobbyHealth.value());

    auto partyRes = lobbyClient->createParty(1001, "Alice", PlayerRating{1600, 100.0f, 10});
    ASSERT_TRUE(partyRes.is_ok()) << partyRes.error().message;
    ASSERT_TRUE(
        lobbyClient->addPartyMember(partyRes.value(), 1002, "Bob", PlayerRating{1580, 100.0f, 8})
            .is_ok());
    ASSERT_TRUE(lobbyClient->enqueueParty(partyRes.value()).is_ok());
    auto matchesRes = lobbyClient->processMatchmaking();
    ASSERT_TRUE(matchesRes.is_ok());
    EXPECT_EQ(matchesRes.value().size(), 1u);

    // ── 4. Two named GameServers (`game-0`, `game-1`) + GameGrpcServers ────
    GameServerConfig gameCfg;
    gameCfg.tickRate = 20;
    auto gameServer1 = std::make_shared<GameServer>(gameCfg);
    auto gameServer2 = std::make_shared<GameServer>(gameCfg);
    ASSERT_TRUE(gameServer1->start().is_ok());
    ASSERT_TRUE(gameServer2->start().is_ok());

    GameGrpcServer gameRpc1(gameServer1, makeServerRpcCfg(certs));
    GameGrpcServer gameRpc2(gameServer2, makeServerRpcCfg(certs));
    ASSERT_TRUE(gameRpc1.start().is_ok());
    ASSERT_TRUE(gameRpc2.start().is_ok());
    ASSERT_GT(gameRpc1.boundPort(), 0u);
    ASSERT_GT(gameRpc2.boundPort(), 0u);

    auto gameClient1 = std::make_shared<GameGrpcClient>(
        makeClientRpcCfg("mesh-game0-cli", {{"127.0.0.1", gameRpc1.boundPort()}}, certs));
    auto gameClient2 = std::make_shared<GameGrpcClient>(
        makeClientRpcCfg("mesh-game1-cli", {{"127.0.0.1", gameRpc2.boundPort()}}, certs));
    ASSERT_TRUE(gameClient1->connect().is_ok());
    ASSERT_TRUE(gameClient2->connect().is_ok());
    auto gameHealth1 = gameClient1->checkHealth();
    auto gameHealth2 = gameClient2->checkHealth();
    ASSERT_TRUE(gameHealth1.is_ok() && gameHealth1.value());
    ASSERT_TRUE(gameHealth2.is_ok() && gameHealth2.value());

    // Exercise direct GameService RPC on node 1 (`game-0`).
    auto instRes = gameClient1->createInstance(42, 50);
    ASSERT_TRUE(instRes.is_ok());
    auto entRes = gameClient1->addPlayer(PlayerId(heroUserId), instRes.value());
    ASSERT_TRUE(entRes.is_ok());
    EXPECT_TRUE(entRes.value().isValid());
    auto gameStatsRes = gameClient1->getStats();
    ASSERT_TRUE(gameStatsRes.is_ok());
    EXPECT_EQ(gameStatsRes.value().playerCount, 1u);
    ASSERT_TRUE(gameClient1->removePlayer(PlayerId(heroUserId)).is_ok());
    ASSERT_TRUE(gameClient1->destroyInstance(instRes.value()).is_ok());

    // ── 5. GatewayServer (remote AuthGrpcClient) + GatewayNetworkRuntime ───
    GatewayConfig gwCfg;
    gwCfg.tcpPort = 0;
    gwCfg.webSocketPort = 0;
    auto gateway = std::make_shared<GatewayServer>(gwCfg, authClient);
    gateway->addRoute(0x0100, 0x01FF, "game", true);
    gateway->addRoute(0x0200, 0x02FF, "lobby", true);
    ASSERT_TRUE(gateway->start().is_ok());

    GatewayNetworkConfig netCfg;
    netCfg.enableTcp = true;
    netCfg.tcpPort = 0;
    netCfg.enableWebSocket = false;
    netCfg.enableQuic = true;
    netCfg.quicPort = 0;
    netCfg.enablePushStreaming = true;
    netCfg.pushPollInterval = std::chrono::milliseconds(10);
    netCfg.enablePushServer = true;
    netCfg.pushBindAddress = "127.0.0.1";
    netCfg.pushPort = 0;
    netCfg.pushRpcTls.certPath = certs.certPath;
    netCfg.pushRpcTls.keyPath = certs.keyPath;
    netCfg.pushRpcTls.autoGenerateSelfSigned = false;
    netCfg.tls.certPath = certs.certPath;
    netCfg.tls.keyPath = certs.keyPath;
    netCfg.tls.bindAddress = "127.0.0.1";

    GatewayNetworkRuntime runtime(gateway, netCfg, nullptr, lobbyClient);
    runtime.registerGameNode("game-0", gameClient1);
    runtime.registerGameNode("game-1", gameClient2);
    ASSERT_TRUE(runtime.start().is_ok());
    const uint16_t gwTcpPort = runtime.boundPort(Protocol::TCP);
    const uint16_t gwQuicPort = runtime.boundPort(Protocol::QUIC);
    const uint16_t gwPushPort = runtime.boundPushRpcPort();
    ASSERT_GT(gwTcpPort, 0u);
    ASSERT_GT(gwQuicPort, 0u);
    ASSERT_GT(gwPushPort, 0u);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // 5a. TCP client with invalid token -> rejected by remote AuthGrpcServer.
    {
        MeshClient badClient;
        ASSERT_TRUE(badClient.connectTcp(gwTcpPort));
        ASSERT_TRUE(badClient.sendString(GatewayOpcode::Authenticate, "invalid.jwt.token"));
        auto authReply = badClient.waitForMessage();
        ASSERT_TRUE(authReply.has_value());
        EXPECT_EQ(authReply->opcode, GatewayOpcode::AuthResult);
        ASSERT_EQ(authReply->payload.size(), 1u);
        EXPECT_EQ(authReply->payload[0], 0x01);
    }

    // 5b. Authenticated TCP client -> Sticky GameNodeRouter + live ServerTransfer
    //     + 20Hz Game push stream + Lobby push stream + GatewayPushClient.
    {
        MeshClient tcpClient;
        ASSERT_TRUE(tcpClient.connectTcp(gwTcpPort));
        ASSERT_TRUE(tcpClient.sendString(GatewayOpcode::Authenticate, accessToken));
        auto authReply = tcpClient.waitForMessage();
        ASSERT_TRUE(authReply.has_value());
        EXPECT_EQ(authReply->opcode, GatewayOpcode::AuthResult);
        ASSERT_EQ(authReply->payload.size(), 1u);
        EXPECT_EQ(authReply->payload[0], 0x00);

        // Forwarded to LobbyGrpcServer (0x0201 -> enqueues heroUserId, replies 0x0202).
        ASSERT_TRUE(tcpClient.sendString(0x0201, "queue_hero"));
        auto lobbyReply = tcpClient.waitForMessage();
        ASSERT_TRUE(lobbyReply.has_value());
        EXPECT_EQ(lobbyReply->opcode, 0x0202u);
        EXPECT_EQ(std::string(lobbyReply->payload.begin(), lobbyReply->payload.end()),
                  "queue_hero");
        EXPECT_TRUE(lobbyServer->isPlayerQueued(heroUserId));

        // Sticky routing: 100% of sequential frames arrive exclusively at assigned node.
        const auto expectedNodeOpt = runtime.gameNodeRouter().selectNode(heroUserId);
        ASSERT_TRUE(expectedNodeOpt.has_value());
        const std::string initialNode = *expectedNodeOpt;
        const std::string targetNode = (initialNode == "game-0") ? "game-1" : "game-0";
        auto& initialServerRpc = (initialNode == "game-0") ? gameRpc1 : gameRpc2;
        auto& otherServerRpc = (initialNode == "game-0") ? gameRpc2 : gameRpc1;

        const uint64_t initBefore = initialServerRpc.forwardedFrameCount();
        const uint64_t otherBefore = otherServerRpc.forwardedFrameCount();
        constexpr int kStickyFrames = 6;
        for (int i = 0; i < kStickyFrames; ++i) {
            const std::string cmd = "move_" + std::to_string(i);
            ASSERT_TRUE(tcpClient.sendString(0x0101, cmd));
            auto gameReply = tcpClient.waitForMessage();
            ASSERT_TRUE(gameReply.has_value());
            EXPECT_EQ(gameReply->opcode, 0x0102u);
            EXPECT_EQ(std::string(gameReply->payload.begin(), gameReply->payload.end()), cmd);
        }
        EXPECT_EQ(initialServerRpc.forwardedFrameCount(), initBefore + kStickyFrames);
        EXPECT_EQ(otherServerRpc.forwardedFrameCount(), otherBefore);

        auto heroSess = gateway->findSessionByUserId(heroUserId);
        ASSERT_TRUE(heroSess.has_value());
        EXPECT_EQ(heroSess->assignedGameNode, initialNode);

        // Live server transfer (`ServerTransfer` -> `MigrationAck`) without dropping socket.
        ASSERT_TRUE(runtime.initiateClientTransfer(heroSess->sessionId, targetNode, 77).is_ok());
        auto transferMsg = tcpClient.waitForOpcode(GatewayOpcode::ServerTransfer);
        ASSERT_TRUE(transferMsg.has_value());
        EXPECT_EQ(std::string(transferMsg->payload.begin(), transferMsg->payload.end()),
                  targetNode + ":77");

        EXPECT_TRUE(tcpClient.isConnected());
        ASSERT_TRUE(tcpClient.sendString(GatewayOpcode::MigrationAck, "ack"));

        // Poll briefly until MigrationAck has flipped the session back to Authenticated.
        const auto deadline = std::chrono::steady_clock::now() + kTimeout;
        while (std::chrono::steady_clock::now() < deadline) {
            auto updated = gateway->getSession(heroSess->sessionId);
            if (updated.has_value() && updated->state == ClientState::Authenticated &&
                updated->assignedGameNode == targetNode) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        auto migratedSess = gateway->getSession(heroSess->sessionId);
        ASSERT_TRUE(migratedSess.has_value());
        EXPECT_EQ(migratedSess->state, ClientState::Authenticated);
        EXPECT_EQ(migratedSess->assignedGameNode, targetNode);
        EXPECT_EQ(migratedSess->assignedInstanceId, 77u);

        // Post-migration frames route 100% exclusively to `targetNode` on same socket.
        const uint64_t initMid = initialServerRpc.forwardedFrameCount();
        const uint64_t otherMid = otherServerRpc.forwardedFrameCount();
        constexpr int kPostMigrateFrames = 4;
        for (int i = 0; i < kPostMigrateFrames; ++i) {
            const std::string cmd = "post_migrate_" + std::to_string(i);
            ASSERT_TRUE(tcpClient.sendString(0x0101, cmd));
            auto gameReply = tcpClient.waitForMessage();
            ASSERT_TRUE(gameReply.has_value());
            EXPECT_EQ(gameReply->opcode, 0x0102u);
            EXPECT_EQ(std::string(gameReply->payload.begin(), gameReply->payload.end()), cmd);
        }
        EXPECT_EQ(otherServerRpc.forwardedFrameCount(), otherMid + kPostMigrateFrames);
        EXPECT_EQ(initialServerRpc.forwardedFrameCount(), initMid);
        EXPECT_TRUE(tcpClient.isConnected());

        // Reverse server-push: 20 Hz AOI broadcasts from GameGrpcServer + Lobby match ready.
        const std::string traceHeader = "00-abcdef0123456789abcdef0123456789-0123456789abcdef-01";
        for (int tick = 0; tick < 4; ++tick) {
            ServerPushFrame worldDelta;
            worldDelta.targetUserIds = {heroUserId};
            worldDelta.opcode = 0x0150;
            const std::string body = "aoi_tick_" + std::to_string(tick);
            worldDelta.payload.assign(body.begin(), body.end());
            worldDelta.traceparent = traceHeader;
            EXPECT_TRUE(otherServerRpc.enqueuePushFrame(std::move(worldDelta)));
            std::this_thread::sleep_for(std::chrono::milliseconds(50));  // 20 Hz cadence
        }

        ServerPushFrame matchReady;
        matchReady.targetUserIds = {heroUserId};
        matchReady.opcode = 0x0210;
        const std::string matchBody = "match_ready_arena_1";
        matchReady.payload.assign(matchBody.begin(), matchBody.end());
        matchReady.traceparent = traceHeader;
        EXPECT_TRUE(lobbyRpc.enqueuePushFrame(std::move(matchReady)));

        for (int tick = 0; tick < 4; ++tick) {
            auto pushed = tcpClient.waitForOpcode(0x0150);
            ASSERT_TRUE(pushed.has_value()) << "Missing 20 Hz pushed frame " << tick;
        }
        auto lobbyPushed = tcpClient.waitForOpcode(0x0210);
        ASSERT_TRUE(lobbyPushed.has_value());
        EXPECT_EQ(std::string(lobbyPushed->payload.begin(), lobbyPushed->payload.end()),
                  "match_ready_arena_1");

        // Direct GatewayPushClient unary push verification with traceparent propagation.
        GatewayPushClient pushClient(
            makeClientRpcCfg("mesh-push-cli", {{"127.0.0.1", gwPushPort}}, certs));
        ASSERT_TRUE(pushClient.connect().is_ok());
        ServerPushBatch directBatch;
        directBatch.sourceNodeId = targetNode;
        ServerPushFrame directFrame;
        directFrame.targetUserIds = {heroUserId};
        directFrame.opcode = 0x0155;
        const std::string directBody = "direct_gateway_push";
        directFrame.payload.assign(directBody.begin(), directBody.end());
        directBatch.frames.push_back(std::move(directFrame));
        auto pushRes = pushClient.pushFrames(directBatch);
        ASSERT_TRUE(pushRes.is_ok()) << pushRes.error().message;
        EXPECT_EQ(pushRes.value(), 1u);
        pushClient.disconnect();

        auto directMsg = tcpClient.waitForOpcode(0x0155);
        ASSERT_TRUE(directMsg.has_value());
        EXPECT_EQ(std::string(directMsg->payload.begin(), directMsg->payload.end()),
                  "direct_gateway_push");
        EXPECT_GE(runtime.pushedFrames(), 6u);
        EXPECT_GE(GameMetrics::instance().counterValue("cgs_gateway_push_traced_frames_total"), 5u);
    }

    // 5c. Authenticated QUIC client (TLS 1.3 strict) -> Gateway -> Game gRPC.
    {
        MeshClient quicClient;
        ASSERT_TRUE(quicClient.connectQuic(gwQuicPort, certs.certPath));
        ASSERT_TRUE(quicClient.sendString(GatewayOpcode::Authenticate, accessToken));
        auto authReply = quicClient.waitForMessage();
        ASSERT_TRUE(authReply.has_value());
        EXPECT_EQ(authReply->opcode, GatewayOpcode::AuthResult);
        ASSERT_EQ(authReply->payload.size(), 1u);
        EXPECT_EQ(authReply->payload[0], 0x00);

        ASSERT_TRUE(quicClient.sendString(0x0101, "quic_spell_cast"));
        auto gameReply = quicClient.waitForMessage();
        ASSERT_TRUE(gameReply.has_value());
        EXPECT_EQ(gameReply->opcode, 0x0102u);
        EXPECT_EQ(std::string(gameReply->payload.begin(), gameReply->payload.end()),
                  "quic_spell_cast");
    }

    // Refresh + logout via AuthGrpcClient.
    auto refreshed = authClient->refreshToken(refreshToken);
    ASSERT_TRUE(refreshed.is_ok());
    ASSERT_TRUE(authClient->logout(refreshed.value().refreshToken).is_ok());

    // Verify W3C traceparent propagation across all 5 services.
    EXPECT_GT(dbRpc.tracedRequestCount(), 0u);
    EXPECT_GT(authRpc.tracedRequestCount(), 0u);
    EXPECT_GT(lobbyRpc.tracedRequestCount(), 0u);
    EXPECT_GT(gameRpc1.tracedRequestCount() + gameRpc2.tracedRequestCount(), 0u);
    EXPECT_GT(GameMetrics::instance().counterValue("cgs_rpc_traced_requests_total"), 0u);
    EXPECT_GE(runtime.forwardedFrames(), 12u);

    // Clean shutdown in dependency order.
    runtime.stop();
    gateway->stop();
    gameClient2->disconnect();
    gameClient1->disconnect();
    lobbyClient->disconnect();
    authClient->disconnect();
    dbClient.disconnect();
    gameRpc2.stop();
    gameRpc1.stop();
    gameServer2->stop();
    gameServer1->stop();
    lobbyRpc.stop();
    lobbyServer->stop();
    authRpc.stop();
    authDb->disconnect();
    dbRpc.stop();
    dbProxyServer->stop();
}

TEST(DistributedMeshIntegrationTest, PushDeliveryBackpressureAndTraceparent) {
    GameMetrics::instance().reset();

    AuthConfig authCfg;
    authCfg.signingKey = std::string(32, 'b');
    auto userRepo = std::make_shared<InMemoryUserRepository>();
    auto tokenStore = std::make_shared<InMemoryTokenStore>();
    auto authServer = std::make_shared<AuthServer>(authCfg, userRepo, tokenStore);

    GatewayConfig gwCfg;
    gwCfg.tcpPort = 0;
    gwCfg.rateLimitCapacity = 10000;
    gwCfg.rateLimitRefillRate = 10000;
    auto gateway = std::make_shared<GatewayServer>(gwCfg, authServer);
    ASSERT_TRUE(gateway->start().is_ok());

    GatewayNetworkConfig netCfg;
    netCfg.enableTcp = true;
    netCfg.tcpPort = 0;
    netCfg.enablePushStreaming = false;
    netCfg.maxPendingOutboundMessages = 1;

    GatewayNetworkRuntime runtime(gateway, netCfg);
    ASSERT_TRUE(runtime.start().is_ok());

    std::atomic<uint64_t> backpressureErrors{0};
    runtime.networkManager().onError.connect([&](SessionId /*sid*/, ErrorCode ec) {
        if (ec == ErrorCode::BackpressureSaturated) {
            backpressureErrors.fetch_add(1, std::memory_order_relaxed);
        }
    });

    // Inject an opcode handler running on the network loop thread so that
    // burst sends synchronously observe tcp stream_conn backpressure (>1 MiB).
    constexpr uint16_t kFloodTriggerOpcode = 0x0080;
    runtime.networkManager().registerHandler(
        kFloodTriggerOpcode, [&](SessionId sid, const NetworkMessage& /*msg*/) {
            NetworkMessage bigPush;
            bigPush.opcode = 0x0160;
            bigPush.payload.assign(32u * 1024u, 0xAB);
            for (int i = 0; i < 64; ++i) {
                if (auto r = runtime.networkManager().send(sid, bigPush); r.is_err()) {
                    break;
                }
            }
        });

    MeshClient client;
    ASSERT_TRUE(client.connectTcp(runtime.boundPort(Protocol::TCP)));
    ASSERT_TRUE(client.sendString(kFloodTriggerOpcode, "flood"));

    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (std::chrono::steady_clock::now() < deadline && backpressureErrors.load() == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_GT(backpressureErrors.load(), 0u);
    EXPECT_GT(GameMetrics::instance().counterValue("cgs_gateway_push_backpressure_drops_total"),
              0u);

    // Also verify deliverPushBatch traceparent propagation directly.
    ServerPushBatch tracedBatch;
    ServerPushFrame tf;
    tf.targetSessionIds = {1};
    tf.opcode = 0x0161;
    tf.payload = {'o', 'k'};
    tf.traceparent = "00-11111111222222223333333344444444-5555555566666666-01";
    tracedBatch.frames.push_back(std::move(tf));
    (void)runtime.deliverPushBatch(tracedBatch);
    EXPECT_GE(GameMetrics::instance().counterValue("cgs_gateway_push_traced_frames_total"), 1u);

    client.close();
    runtime.stop();
    gateway->stop();
}

TEST(DistributedMeshRateLimitTest, TwoTCPSessionsSharePerIpGatewayBucket) {
    auto userRepo = std::make_shared<InMemoryUserRepository>();
    auto tokenStore = std::make_shared<InMemoryTokenStore>();
    AuthConfig authCfg;
    authCfg.signingKey = "rate-limit-test-key-at-least-32-bytes-long!";
    auto authServer = std::make_shared<AuthServer>(authCfg, userRepo, tokenStore);

    GatewayConfig gwCfg;
    gwCfg.maxConnections = 64;
    gwCfg.rateLimitCapacity = 3;
    gwCfg.rateLimitRefillRate = 1;
    gwCfg.authTimeout = std::chrono::seconds{30};
    gwCfg.idleTimeout = std::chrono::seconds{60};

    auto gateway = std::make_shared<GatewayServer>(gwCfg, authServer);
    gateway->addRoute(0x0300, 0x03FF, "chat", false);
    ASSERT_TRUE(gateway->start().is_ok());

    GatewayNetworkConfig netCfg;
    netCfg.enableTcp = true;
    netCfg.tcpPort = 0;

    GatewayNetworkRuntime runtime(gateway, netCfg);
    runtime.networkManager().registerHandler(0x0350, [&](SessionId sid, const NetworkMessage& msg) {
        auto res = gateway->handleMessage(sid, msg.opcode, msg.payload);
        if (res.is_err() &&
            cgs::foundation::errorCode(res.error()) == ErrorCode::GatewayRateLimited) {
            NetworkMessage reply;
            reply.opcode = 0x03FF;
            (void)runtime.networkManager().send(sid, reply);
            return;
        }
        if (res.is_ok()) {
            NetworkMessage reply;
            reply.opcode = 0x0351;
            (void)runtime.networkManager().send(sid, reply);
        }
    });
    ASSERT_TRUE(runtime.start().is_ok());

    const uint16_t port = runtime.boundPort(Protocol::TCP);
    ASSERT_GT(port, 0u);

    MeshClient c1;
    MeshClient c2;
    ASSERT_TRUE(c1.connectTcp(port));
    ASSERT_TRUE(c2.connectTcp(port));

    // Wait briefly for both sessions to register on GatewayServer.
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (gateway->stats().totalConnections < 2u && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(gateway->stats().totalConnections, 2u);

    // Exhaust the 3-token 127.0.0.1 bucket using c1 (2) + c2 (1).
    ASSERT_TRUE(c1.sendString(0x0350, "a"));
    ASSERT_TRUE(c1.waitForMessage().has_value());
    ASSERT_TRUE(c1.sendString(0x0350, "b"));
    ASSERT_TRUE(c1.waitForMessage().has_value());
    ASSERT_TRUE(c2.sendString(0x0350, "c"));
    ASSERT_TRUE(c2.waitForMessage().has_value());

    // 4th message on c2 hits the shared 127.0.0.1 rate-limit bucket -> 0x03FF.
    ASSERT_TRUE(c2.sendString(0x0350, "d"));
    auto throttled = c2.waitForMessage();
    ASSERT_TRUE(throttled.has_value());
    EXPECT_EQ(throttled->opcode, 0x03FFu);
    EXPECT_GE(gateway->stats().rateLimitHits, 1u);

    runtime.stop();
    gateway->stop();
}

TEST(DistributedMeshIntegrationTest, RpcInterceptorGzipCircuitBreakerAndDbPoolMetrics) {
    // 1. ServiceRpcServer with gzip + custom interceptor & ServiceRpcClient with
    //    gzip + circuit breaker + active health refresh.
    ServiceRpcServerConfig rpcSrvCfg;
    rpcSrvCfg.serviceName = "cgs.test.v1.EchoService";
    rpcSrvCfg.bindAddress = "127.0.0.1";
    rpcSrvCfg.port = 0;
    rpcSrvCfg.enableGzipCompression = true;

    ServiceRpcServer rpcServer(rpcSrvCfg);
    std::atomic<uint64_t> customInterceptorCalls{0};
    rpcServer.addInterceptor(
        [&](std::string_view fullMethod, const std::vector<std::pair<std::string, std::string>>&)
            -> cgs::foundation::GameResult<void> {
            if (fullMethod == "/cgs.test.v1.EchoService/Echo") {
                customInterceptorCalls.fetch_add(1, std::memory_order_relaxed);
            }
            return cgs::foundation::GameResult<void>::ok(std::monostate{});
        });
    rpcServer.registerUnary(
        "/cgs.test.v1.EchoService/Echo",
        [](const RpcCallContext&, const kcenon::container::value_container& req) {
            kcenon::container::value_container resp;
            rpc_codec::setString(resp, "echo", rpc_codec::getString(req, "msg"));
            return cgs::foundation::GameResult<kcenon::container::value_container>::ok(
                std::move(resp));
        });
    ASSERT_TRUE(rpcServer.start().is_ok());

    ServiceRpcClientConfig rpcCliCfg;
    rpcCliCfg.clientId = "echo-test-client";
    rpcCliCfg.endpoints = {RpcEndpoint{"127.0.0.1", rpcServer.boundPort()}};
    rpcCliCfg.tls.caPath = rpcServer.activeCertPath();
    rpcCliCfg.enableGzipCompression = true;
    rpcCliCfg.circuitFailureThreshold = 2;
    rpcCliCfg.circuitResetTimeout = std::chrono::milliseconds(50);

    ServiceRpcClient rpcClient(rpcCliCfg);
    ASSERT_TRUE(rpcClient.connect().is_ok());
    EXPECT_EQ(rpcClient.circuitState(), RpcCircuitState::Closed);
    EXPECT_EQ(rpcClient.refreshEndpointHealth("cgs.test.v1.EchoService"), 1u);

    kcenon::container::value_container echoReq;
    rpc_codec::setString(echoReq, "msg", std::string(1024, 'x'));
    auto echoRes = rpcClient.callUnary("/cgs.test.v1.EchoService/Echo", echoReq);
    ASSERT_TRUE(echoRes.is_ok()) << echoRes.error().message;
    EXPECT_EQ(rpc_codec::getString(echoRes.value(), "echo"), std::string(1024, 'x'));
    EXPECT_GE(customInterceptorCalls.load(std::memory_order_relaxed), 1u);
    EXPECT_GE(rpcServer.interceptorCallCount(), 1u);

    // Trip circuit breaker Open via NOT_SERVING health probes, then recover.
    rpcServer.setServing(false);
    EXPECT_EQ(rpcClient.refreshEndpointHealth("cgs.test.v1.EchoService"), 0u);
    EXPECT_EQ(rpcClient.refreshEndpointHealth("cgs.test.v1.EchoService"), 0u);
    EXPECT_EQ(rpcClient.circuitState(), RpcCircuitState::Open);

    // Wait past open duration so HalfOpen health probe succeeds and closes breaker.
    std::this_thread::sleep_for(std::chrono::milliseconds(75));
    rpcServer.setServing(true);
    EXPECT_EQ(rpcClient.refreshEndpointHealth("cgs.test.v1.EchoService"), 1u);
    EXPECT_EQ(rpcClient.circuitState(), RpcCircuitState::Closed);

    rpcClient.disconnect();
    rpcServer.stop();

    // 2. DBProxy over gzip-enabled gRPC backed by SQLite :memory: emits cgs_db_pool_*.
    DBProxyConfig dbCfg;
    dbCfg.primary.connectionString = ":memory:";
    dbCfg.primary.dbType = DatabaseType::SQLite;
    dbCfg.primary.minConnections = 1;
    dbCfg.primary.maxConnections = 1;

    auto dbServer = std::make_shared<DBProxyServer>(dbCfg);
    ASSERT_TRUE(dbServer->start().is_ok());

    ServiceRpcServerConfig dbRpcCfg;
    dbRpcCfg.bindAddress = "127.0.0.1";
    dbRpcCfg.port = 0;
    DBProxyGrpcServer dbGrpc(dbServer, dbRpcCfg);
    ASSERT_TRUE(dbGrpc.start().is_ok());

    ServiceRpcClientConfig dbCliCfg;
    dbCliCfg.clientId = "dbproxy-gzip-client";
    dbCliCfg.endpoints = {RpcEndpoint{"127.0.0.1", dbGrpc.boundPort()}};
    dbCliCfg.tls.caPath = dbGrpc.activeCertPath();
    dbCliCfg.enableGzipCompression = true;
    DBProxyGrpcClient dbClient(dbCliCfg);
    ASSERT_TRUE(dbClient.connect().is_ok());
    EXPECT_EQ(dbClient.refreshEndpointHealth(), 1u);

    ASSERT_TRUE(
        dbClient.execute("CREATE TABLE IF NOT EXISTS items (id INTEGER PRIMARY KEY, name TEXT);")
            .is_ok());
    ASSERT_TRUE(dbClient.execute("INSERT INTO items (id, name) VALUES (1, 'sword');").is_ok());
    auto rows = dbClient.query("SELECT id, name FROM items WHERE id = 1;");
    ASSERT_TRUE(rows.is_ok());
    ASSERT_EQ(rows.value().size(), 1u);

    const std::string prom = cgs::foundation::GameMetrics::instance().scrape();
    EXPECT_NE(prom.find("cgs_db_pool_active"), std::string::npos);
    EXPECT_NE(prom.find("cgs_db_pool_idle"), std::string::npos);
    EXPECT_NE(prom.find("cgs_db_pool_wait_ms"), std::string::npos);
    EXPECT_NE(prom.find("cgs_rpc_server_duration_ms"), std::string::npos);
    EXPECT_NE(prom.find("cgs_rpc_interceptor_calls_total"), std::string::npos);
    EXPECT_NE(prom.find("cgs_rpc_net_"), std::string::npos);

    dbClient.disconnect();
    dbGrpc.stop();
    dbServer->stop();
}

TEST(DistributedMeshIntegrationTest, GameServerWalSnapshotCrashRecovery) {
    const auto stamp = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto liveRoot = std::filesystem::temp_directory_path() / ("cgs_crash_live_" + stamp);
    const auto crashedRoot = std::filesystem::temp_directory_path() / ("cgs_crash_copy_" + stamp);
    struct DirCleanup {
        std::filesystem::path a;
        std::filesystem::path b;
        ~DirCleanup() {
            std::error_code ec;
            std::filesystem::remove_all(a, ec);
            std::filesystem::remove_all(b, ec);
        }
    } cleanup{liveRoot, crashedRoot};

    PersistenceConfig pCfg1;
    pCfg1.wal.directory = liveRoot / "wal";
    pCfg1.wal.syncOnWrite = true;
    pCfg1.snapshot.directory = liveRoot / "snapshots";
    pCfg1.snapshot.maxRetained = 3;
    pCfg1.snapshotInterval = std::chrono::seconds{300};

    {
        GameServer gs1(GameServerConfig{.tickRate = 20, .maxInstances = 32});
        PersistenceManager pm1(pCfg1);
        ASSERT_TRUE(attachGamePersistence(gs1, pm1).is_ok());

        auto inst = gs1.createInstance(1, 32);
        ASSERT_TRUE(inst.is_ok());
        ASSERT_TRUE(gs1.addPlayer(PlayerId(101), inst.value()).is_ok());
        ASSERT_TRUE(gs1.addPlayer(PlayerId(102), inst.value()).is_ok());
        ASSERT_TRUE(gs1.setPlayerPosition(PlayerId(101), 12.5f, 1.0f, -4.5f).is_ok());
        auto dmgRes = gs1.applyPlayerDamage(PlayerId(101), 25);
        ASSERT_TRUE(dmgRes.is_ok());
        EXPECT_EQ(dmgRes.value(), 75);

        // Snapshot truncates WAL up to current sequence.
        ASSERT_TRUE(pm1.takeSnapshot().is_ok());

        // Apply post-snapshot mutations recorded ONLY in WAL before simulated SIGKILL.
        ASSERT_TRUE(gs1.setPlayerPosition(PlayerId(101), 88.0f, 2.0f, -9.0f).is_ok());
        ASSERT_TRUE(gs1.addPlayer(PlayerId(103), inst.value()).is_ok());
        ASSERT_TRUE(gs1.setPlayerPosition(PlayerId(103), 3.0f, 4.0f, 5.0f).is_ok());
        ASSERT_TRUE(gs1.removePlayer(PlayerId(102)).is_ok());
        EXPECT_GE(pm1.pendingWalEntries(), 3u);

        // Copy on-disk WAL + snapshot state before clean stop() writes another snapshot.
        std::filesystem::copy(liveRoot, crashedRoot, std::filesystem::copy_options::recursive);
        pm1.stop();
        gs1.stop();
    }

    PersistenceConfig pCfg2;
    pCfg2.wal.directory = crashedRoot / "wal";
    pCfg2.wal.syncOnWrite = false;
    pCfg2.snapshot.directory = crashedRoot / "snapshots";
    pCfg2.snapshot.maxRetained = 3;
    pCfg2.snapshotInterval = std::chrono::seconds{300};

    GameServer gs2(GameServerConfig{.tickRate = 20, .maxInstances = 32});
    PersistenceManager pm2(pCfg2);
    ASSERT_TRUE(attachGamePersistence(gs2, pm2).is_ok());

    const auto p101 = gs2.getPlayerState(PlayerId(101));
    ASSERT_TRUE(p101.has_value());
    EXPECT_FLOAT_EQ(p101->x, 88.0f);
    EXPECT_FLOAT_EQ(p101->y, 2.0f);
    EXPECT_FLOAT_EQ(p101->z, -9.0f);
    EXPECT_EQ(p101->health, 75);

    const auto p103 = gs2.getPlayerState(PlayerId(103));
    ASSERT_TRUE(p103.has_value());
    EXPECT_FLOAT_EQ(p103->x, 3.0f);
    EXPECT_FLOAT_EQ(p103->y, 4.0f);
    EXPECT_FLOAT_EQ(p103->z, 5.0f);

    EXPECT_FALSE(gs2.getPlayerState(PlayerId(102)).has_value());
    EXPECT_EQ(gs2.stats().playerCount, 2u);

    const std::string prom = GameMetrics::instance().scrape();
    EXPECT_NE(prom.find("cgs_wal_pending_entries"), std::string::npos);

    pm2.stop();
    gs2.stop();
}

TEST(DistributedMeshIntegrationTest, FullFiveServicePlayerLifecycleEndToEnd) {
    auto certsRes = generateSelfSignedTlsCerts("full_e2e");
    ASSERT_TRUE(certsRes.is_ok()) << certsRes.error().message;
    const auto& certs = certsRes.value();

    // 1. DBProxy (SQLite :memory:) + gRPC server.
    DBProxyConfig dbCfg;
    dbCfg.primary.connectionString = ":memory:";
    dbCfg.primary.dbType = DatabaseType::SQLite;
    dbCfg.primary.minConnections = 1;
    dbCfg.primary.maxConnections = 1;
    auto dbServer = std::make_shared<DBProxyServer>(dbCfg);
    ASSERT_TRUE(dbServer->start().is_ok());
    DBProxyGrpcServer dbGrpc(dbServer, makeServerRpcCfg(certs));
    ASSERT_TRUE(dbGrpc.start().is_ok());

    auto dbClient = std::make_shared<DBProxyGrpcClient>(
        makeClientRpcCfg("e2e-db-client", {RpcEndpoint{"127.0.0.1", dbGrpc.boundPort()}}, certs));
    ASSERT_TRUE(dbClient->connect().is_ok());

    // 2. AuthService.
    AuthConfig authCfg;
    authCfg.signingKey = "full-five-service-e2e-signing-key-32-bytes!!";
    authCfg.rateLimitMaxAttempts = 100;
    auto authServer = std::make_shared<AuthServer>(authCfg,
                                                   std::make_shared<InMemoryUserRepository>(),
                                                   std::make_shared<InMemoryTokenStore>());
    AuthGrpcServer authGrpc(authServer, makeServerRpcCfg(certs));
    ASSERT_TRUE(authGrpc.start().is_ok());

    auto authClient = std::make_shared<AuthGrpcClient>(makeClientRpcCfg(
        "e2e-auth-client", {RpcEndpoint{"127.0.0.1", authGrpc.boundPort()}}, certs));
    ASSERT_TRUE(authClient->connect().is_ok());

    // 3. GameService with persistence + DBProxy + 20 Hz AOI push.
    const auto persistRoot =
        std::filesystem::temp_directory_path() /
        ("cgs_e2e_persist_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct RmDir {
        std::filesystem::path dir;
        ~RmDir() {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } persistCleanup{persistRoot};

    auto gameServer = std::make_shared<GameServer>(GameServerConfig{.tickRate = 20});
    PersistenceConfig gamePersistCfg;
    gamePersistCfg.wal.directory = persistRoot / "wal";
    gamePersistCfg.wal.syncOnWrite = false;
    gamePersistCfg.snapshot.directory = persistRoot / "snapshots";
    gamePersistCfg.snapshotInterval = std::chrono::seconds{60};
    PersistenceManager persistence(gamePersistCfg);
    ASSERT_TRUE(attachGamePersistence(*gameServer, persistence, dbClient).is_ok());
    ASSERT_TRUE(gameServer->start().is_ok());

    GameGrpcServer gameGrpc(gameServer, makeServerRpcCfg(certs));
    gameGrpc.enableAoiDeltaPush(true);
    ASSERT_TRUE(gameGrpc.start().is_ok());

    auto gameClient = std::make_shared<GameGrpcClient>(makeClientRpcCfg(
        "e2e-game-client", {RpcEndpoint{"127.0.0.1", gameGrpc.boundPort()}}, certs));
    ASSERT_TRUE(gameClient->connect().is_ok());

    // 4. LobbyService + gRPC server.
    LobbyConfig lobbyCfg;
    lobbyCfg.queueConfig.minPlayersPerMatch = 2;
    lobbyCfg.queueConfig.maxPlayersPerMatch = 2;
    auto lobbyServer = std::make_shared<LobbyServer>(lobbyCfg);
    ASSERT_TRUE(lobbyServer->start().is_ok());
    LobbyGrpcServer lobbyGrpc(lobbyServer, makeServerRpcCfg(certs));
    ASSERT_TRUE(lobbyGrpc.start().is_ok());

    auto lobbyClient = std::make_shared<LobbyGrpcClient>(makeClientRpcCfg(
        "e2e-lobby-client", {RpcEndpoint{"127.0.0.1", lobbyGrpc.boundPort()}}, certs));
    ASSERT_TRUE(lobbyClient->connect().is_ok());

    // 5. GatewayServer + GatewayNetworkRuntime with direct push RPC listener.
    GatewayConfig gwCfg;
    gwCfg.tcpPort = 0;
    gwCfg.webSocketPort = 0;
    gwCfg.rateLimitCapacity = 200;
    gwCfg.rateLimitRefillRate = 100;
    auto gateway = std::make_shared<GatewayServer>(gwCfg, authClient);
    gateway->addRoute(0x0100, 0x01FF, "game", true);
    gateway->addRoute(0x0200, 0x02FF, "lobby", true);
    ASSERT_TRUE(gateway->start().is_ok());

    GatewayNetworkConfig netCfg;
    netCfg.enableTcp = true;
    netCfg.tcpPort = 0;
    netCfg.enablePushStreaming = true;
    netCfg.pushPollInterval = std::chrono::milliseconds(10);
    netCfg.enablePushServer = true;
    netCfg.pushBindAddress = "127.0.0.1";
    netCfg.pushPort = 0;
    netCfg.pushRpcTls.certPath = certs.certPath;
    netCfg.pushRpcTls.keyPath = certs.keyPath;
    netCfg.pushRpcTls.caPath = certs.certPath;

    GatewayNetworkRuntime runtime(gateway, netCfg, nullptr, lobbyClient);
    runtime.registerGameNode("game-0", gameClient);
    ASSERT_TRUE(runtime.start().is_ok());
    ASSERT_GT(runtime.boundPushRpcPort(), 0u);

    auto gwPushCliCfg = makeClientRpcCfg(
        "lobby-gw-push", {RpcEndpoint{"127.0.0.1", runtime.boundPushRpcPort()}}, certs);
    auto gatewayPushClient = std::make_shared<GatewayPushClient>(gwPushCliCfg);
    ASSERT_TRUE(gatewayPushClient->connect().is_ok());

    auto gameForLobby = std::make_shared<GameGrpcClient>(makeClientRpcCfg(
        "lobby-game-client", {RpcEndpoint{"127.0.0.1", gameGrpc.boundPort()}}, certs));
    ASSERT_TRUE(gameForLobby->connect().is_ok());

    LobbyMatchmakingConfig mmCfg;
    mmCfg.tickInterval = std::chrono::milliseconds(30);
    LobbyMatchmakingCoordinator matchmaking(
        lobbyServer, mmCfg, &lobbyGrpc, gatewayPushClient, {{"game-0", gameForLobby}});
    matchmaking.start();

    const uint16_t gwTcpPort = runtime.boundPort(Protocol::TCP);
    MeshClient c1;
    MeshClient c2;
    ASSERT_TRUE(c1.connectTcp(gwTcpPort));
    ASSERT_TRUE(c2.connectTcp(gwTcpPort));

    auto registerLoginAuth = [&](MeshClient& cli, const std::string& user) {
        const std::string reg = R"({"username":")" + user + R"(","email":")" + user +
                                R"(@e2e.test","password":"StrongPass1!"})";
        ASSERT_TRUE(cli.sendString(GatewayOpcode::Register, reg));
        auto regReply = cli.waitForOpcode(GatewayOpcode::AuthTokensReply);
        ASSERT_TRUE(regReply.has_value());

        const std::string login = R"({"username":")" + user + R"(","password":"StrongPass1!"})";
        ASSERT_TRUE(cli.sendString(GatewayOpcode::Login, login));
        auto loginReply = cli.waitForOpcode(GatewayOpcode::AuthTokensReply);
        ASSERT_TRUE(loginReply.has_value());
        auto parsed = json::parseFlatObject(
            std::string(loginReply->payload.begin(), loginReply->payload.end()));
        ASSERT_TRUE(parsed.has_value());
        ASSERT_EQ((*parsed)["ok"], "true");
        const std::string token = (*parsed)["access_token"];
        ASSERT_FALSE(token.empty());

        ASSERT_TRUE(cli.sendString(GatewayOpcode::Authenticate, token));
        auto authAck = cli.waitForOpcode(GatewayOpcode::AuthResult);
        ASSERT_TRUE(authAck.has_value());
        ASSERT_EQ(authAck->payload.size(), 1u);
        EXPECT_EQ(authAck->payload[0], 0x00);
    };

    registerLoginAuth(c1, "e2e_player1");
    registerLoginAuth(c2, "e2e_player2");

    // Both players join Lobby matchmaking queue via Gateway.
    ASSERT_TRUE(c1.sendString(LobbyOpcode::QueueRequest, "duel"));
    ASSERT_TRUE(c1.waitForOpcode(LobbyOpcode::QueueAck).has_value());
    ASSERT_TRUE(c2.sendString(LobbyOpcode::QueueRequest, "duel"));
    ASSERT_TRUE(c2.waitForOpcode(LobbyOpcode::QueueAck).has_value());

    // Automatic matchmaking tick allocates Game instance and pushes MatchReady.
    auto m1 = c1.waitForOpcode(LobbyOpcode::MatchReady);
    auto m2 = c2.waitForOpcode(LobbyOpcode::MatchReady);
    ASSERT_TRUE(m1.has_value());
    ASSERT_TRUE(m2.has_value());
    EXPECT_GE(matchmaking.matchesPlaced(), 1u);
    EXPECT_EQ(gameServer->stats().playerCount, 2u);

    // Client sends real Move opcode (0x0110) through Gateway sticky route.
    std::vector<uint8_t> movePayload;
    auto pushFloat = [&](float f) {
        const uint32_t bits = std::bit_cast<uint32_t>(f);
        for (int i = 0; i < 4; ++i) {
            movePayload.push_back(static_cast<uint8_t>((bits >> (i * 8)) & 0xFFu));
        }
    };
    pushFloat(42.0f);
    pushFloat(3.0f);
    pushFloat(-15.5f);
    ASSERT_TRUE(c1.send(GameOpcode::Move, movePayload));
    auto moveAck = c1.waitForOpcode(GameOpcode::MoveAck);
    ASSERT_TRUE(moveAck.has_value());

    // 20 Hz AOI delta push is pushed from GameGrpcServer through Gateway.
    auto aoi1 = c1.waitForOpcode(GameOpcode::AoiDeltaPush);
    auto aoi2 = c2.waitForOpcode(GameOpcode::AoiDeltaPush);
    ASSERT_TRUE(aoi1.has_value());
    ASSERT_TRUE(aoi2.has_value());

    // Persistence synced player rows through DBProxy.
    auto dbRows = dbClient->query("SELECT COUNT(*) AS cnt FROM cgs_player_states;");
    ASSERT_TRUE(dbRows.is_ok());
    ASSERT_FALSE(dbRows.value().empty());

    matchmaking.stop();
    c1.close();
    c2.close();
    runtime.stop();
    gateway->stop();
    gameGrpc.stop();
    persistence.stop();
    gameServer->stop();
    lobbyGrpc.stop();
    lobbyServer->stop();
    authGrpc.stop();
    dbGrpc.stop();
    dbServer->stop();
    gatewayPushClient->disconnect();
    gameForLobby->disconnect();
    lobbyClient->disconnect();
    gameClient->disconnect();
    authClient->disconnect();
    dbClient->disconnect();
}

TEST(DistributedMeshIntegrationTest, GatewayAutomaticEvictionClosesSockets) {
    AuthConfig authCfg;
    authCfg.signingKey = "eviction-test-signing-key-32-bytes-minimum!!";
    auto authServer = std::make_shared<AuthServer>(authCfg,
                                                   std::make_shared<InMemoryUserRepository>(),
                                                   std::make_shared<InMemoryTokenStore>());
    ASSERT_TRUE(authServer->registerUser({"idleuser", "idle@test.com", "StrongPass1!"}).is_ok());
    auto loginRes = authServer->login("idleuser", "StrongPass1!", "127.0.0.1");
    ASSERT_TRUE(loginRes.is_ok());

    GatewayConfig gwCfg;
    gwCfg.tcpPort = 0;
    gwCfg.webSocketPort = 0;
    gwCfg.authTimeout = std::chrono::seconds{1};
    gwCfg.idleTimeout = std::chrono::seconds{1};
    auto gateway = std::make_shared<GatewayServer>(gwCfg, authServer);
    ASSERT_TRUE(gateway->start().is_ok());

    GatewayNetworkConfig netCfg;
    netCfg.enableTcp = true;
    netCfg.tcpPort = 0;
    netCfg.enablePushStreaming = false;
    netCfg.enableMaintenanceTimer = true;
    netCfg.maintenanceInterval = std::chrono::milliseconds(50);

    GatewayNetworkRuntime runtime(gateway, netCfg);
    ASSERT_TRUE(runtime.start().is_ok());
    const uint16_t port = runtime.boundPort(Protocol::TCP);

    MeshClient unauthCli;
    MeshClient idleCli;
    ASSERT_TRUE(unauthCli.connectTcp(port));
    ASSERT_TRUE(idleCli.connectTcp(port));
    ASSERT_TRUE(idleCli.sendString(GatewayOpcode::Authenticate, loginRes.value().accessToken));
    ASSERT_TRUE(idleCli.waitForOpcode(GatewayOpcode::AuthResult).has_value());

    // Wait up to 4 seconds for automatic 1s auth + idle timeout eviction + socket close.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (std::chrono::steady_clock::now() < deadline) {
        if (gateway->stats().totalConnections == 0u && !unauthCli.isConnected() &&
            !idleCli.isConnected()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    EXPECT_EQ(gateway->stats().totalConnections, 0u);
    EXPECT_FALSE(unauthCli.isConnected());
    EXPECT_FALSE(idleCli.isConnected());

    runtime.stop();
    gateway->stop();
}

TEST(DistributedMeshIntegrationTest, AuthHttpAdapterJsonFlow) {
    AuthConfig authCfg;
    authCfg.signingKey = "auth-http-adapter-test-signing-key-32-bytes!";
    authCfg.rateLimitMaxAttempts = 50;
    auto authServer = std::make_shared<AuthServer>(authCfg,
                                                   std::make_shared<InMemoryUserRepository>(),
                                                   std::make_shared<InMemoryTokenStore>());

    AuthHttpConfig httpCfg;
    httpCfg.enabled = true;
    httpCfg.bindAddress = "127.0.0.1";
    httpCfg.port = 0;
    AuthHttpAdapter adapter(authServer, httpCfg);
    ASSERT_TRUE(adapter.start().is_ok());
    const uint16_t port = adapter.boundPort();
    ASSERT_GT(port, 0u);

    using namespace kcenon::network;
    facade::http_facade::client_config cliCfg;
    cliCfg.host = "127.0.0.1";
    cliCfg.port = port;
    cliCfg.timeout = kTimeout;

    // 1. POST /auth/register
    http::http_request regReq;
    regReq.method = "POST";
    regReq.target = "/auth/register";
    regReq.set_header("Content-Type", "application/json");
    regReq.set_body(
        R"({"username":"httpuser1","email":"httpuser1@test.com","password":"StrongPass1!"})");
    auto regRes = facade::http_facade::send_request(cliCfg, regReq);
    ASSERT_TRUE(regRes.is_ok()) << regRes.error().message;
    EXPECT_EQ(regRes.value().status_code, 201);

    // 2. POST /auth/login
    http::http_request loginReq;
    loginReq.method = "POST";
    loginReq.target = "/auth/login";
    loginReq.set_header("Content-Type", "application/json");
    loginReq.set_body(R"({"username":"httpuser1","password":"StrongPass1!"})");
    auto loginRes = facade::http_facade::send_request(cliCfg, loginReq);
    ASSERT_TRUE(loginRes.is_ok()) << loginRes.error().message;
    EXPECT_EQ(loginRes.value().status_code, 200);
    auto loginFields = json::parseFlatObject(loginRes.value().body_string());
    ASSERT_TRUE(loginFields.has_value());
    const std::string access = (*loginFields)["access_token"];
    const std::string refresh = (*loginFields)["refresh_token"];
    ASSERT_FALSE(access.empty());
    ASSERT_FALSE(refresh.empty());

    // 3. GET /auth/validate
    http::http_request valReq;
    valReq.method = "GET";
    valReq.target = "/auth/validate";
    valReq.set_header("Authorization", "Bearer " + access);
    auto valRes = facade::http_facade::send_request(cliCfg, valReq);
    ASSERT_TRUE(valRes.is_ok()) << valRes.error().message;
    EXPECT_EQ(valRes.value().status_code, 200);

    // 4. POST /auth/refresh
    http::http_request refReq;
    refReq.method = "POST";
    refReq.target = "/auth/refresh";
    refReq.set_header("Content-Type", "application/json");
    refReq.set_body(std::string(R"({"refresh_token":")") + refresh + R"("})");
    auto refRes = facade::http_facade::send_request(cliCfg, refReq);
    ASSERT_TRUE(refRes.is_ok()) << refRes.error().message;
    EXPECT_EQ(refRes.value().status_code, 200);

    adapter.stop();
}

namespace {

bool writePemKeyAndCert(EVP_PKEY* key,
                        X509* cert,
                        const std::string& keyPath,
                        const std::string& certPath) {
    bool ok = false;
    if (FILE* kf = std::fopen(keyPath.c_str(), "wb")) {
        ok = (::PEM_write_PrivateKey(kf, key, nullptr, nullptr, 0, nullptr, nullptr) == 1);
        std::fclose(kf);
    }
    if (!ok) {
        return false;
    }
    ok = false;
    if (FILE* cf = std::fopen(certPath.c_str(), "wb")) {
        ok = (::PEM_write_X509(cf, cert) == 1);
        std::fclose(cf);
    }
    return ok;
}

void addX509Ext(X509* issuer, X509* subject, int nid, const char* value) {
    X509V3_CTX ctx{};
    X509V3_set_ctx_nodb(&ctx);
    ::X509V3_set_ctx(&ctx, issuer, subject, nullptr, nullptr, 0);
    if (X509_EXTENSION* ext = ::X509V3_EXT_conf_nid(nullptr, &ctx, nid, value)) {
        ::X509_add_ext(subject, ext, -1);
        ::X509_EXTENSION_free(ext);
    }
}

struct StrictMtlsTestBundle {
    std::string caCertPath;
    std::string serverCertPath;
    std::string serverKeyPath;
    std::string clientCertPath;
    std::string clientKeyPath;
    std::string untrustedCertPath;
    std::string untrustedKeyPath;

    StrictMtlsTestBundle() = default;
    StrictMtlsTestBundle(const StrictMtlsTestBundle&) = delete;
    StrictMtlsTestBundle& operator=(const StrictMtlsTestBundle&) = delete;

    StrictMtlsTestBundle(StrictMtlsTestBundle&& other) noexcept
        : caCertPath(std::move(other.caCertPath)),
          serverCertPath(std::move(other.serverCertPath)),
          serverKeyPath(std::move(other.serverKeyPath)),
          clientCertPath(std::move(other.clientCertPath)),
          clientKeyPath(std::move(other.clientKeyPath)),
          untrustedCertPath(std::move(other.untrustedCertPath)),
          untrustedKeyPath(std::move(other.untrustedKeyPath)) {
        other.clearPaths();
    }

    StrictMtlsTestBundle& operator=(StrictMtlsTestBundle&& other) noexcept {
        if (this != &other) {
            removeFiles();
            caCertPath = std::move(other.caCertPath);
            serverCertPath = std::move(other.serverCertPath);
            serverKeyPath = std::move(other.serverKeyPath);
            clientCertPath = std::move(other.clientCertPath);
            clientKeyPath = std::move(other.clientKeyPath);
            untrustedCertPath = std::move(other.untrustedCertPath);
            untrustedKeyPath = std::move(other.untrustedKeyPath);
            other.clearPaths();
        }
        return *this;
    }

    ~StrictMtlsTestBundle() { removeFiles(); }

    void clearPaths() noexcept {
        caCertPath.clear();
        serverCertPath.clear();
        serverKeyPath.clear();
        clientCertPath.clear();
        clientKeyPath.clear();
        untrustedCertPath.clear();
        untrustedKeyPath.clear();
    }

    void removeFiles() noexcept {
        for (const auto& p : {caCertPath,
                              serverCertPath,
                              serverKeyPath,
                              clientCertPath,
                              clientKeyPath,
                              untrustedCertPath,
                              untrustedKeyPath}) {
            if (!p.empty()) {
                std::remove(p.c_str());
            }
        }
        clearPaths();
    }

    static std::optional<StrictMtlsTestBundle> generate() {
        const auto dir = std::filesystem::temp_directory_path();
        const auto tag =
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());

        StrictMtlsTestBundle bundle;
        bundle.caCertPath = (dir / ("cgs_mtls_ca_" + tag + ".pem")).string();
        bundle.serverCertPath = (dir / ("cgs_mtls_srv_cert_" + tag + ".pem")).string();
        bundle.serverKeyPath = (dir / ("cgs_mtls_srv_key_" + tag + ".pem")).string();
        bundle.clientCertPath = (dir / ("cgs_mtls_cli_cert_" + tag + ".pem")).string();
        bundle.clientKeyPath = (dir / ("cgs_mtls_cli_key_" + tag + ".pem")).string();
        bundle.untrustedCertPath = (dir / ("cgs_mtls_bad_cert_" + tag + ".pem")).string();
        bundle.untrustedKeyPath = (dir / ("cgs_mtls_bad_key_" + tag + ".pem")).string();

        auto makeCert = [](EVP_PKEY* subjectKey,
                           EVP_PKEY* issuerKey,
                           X509* issuerCert,
                           const char* cn,
                           long serial,
                           bool isCa,
                           const char* san,
                           const char* eku) -> X509* {
            X509* x = ::X509_new();
            if (!x) {
                return nullptr;
            }
            ::X509_set_version(x, 2);
            ::ASN1_INTEGER_set(::X509_get_serialNumber(x), serial);
            ::X509_gmtime_adj(::X509_get_notBefore(x), -60);
            ::X509_gmtime_adj(::X509_get_notAfter(x), 3600);
            ::X509_set_pubkey(x, subjectKey);

            X509_NAME* subj = ::X509_NAME_new();
            ::X509_NAME_add_entry_by_txt(
                subj, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(cn), -1, -1, 0);
            ::X509_set_subject_name(x, subj);
            ::X509_set_issuer_name(x, issuerCert ? ::X509_get_subject_name(issuerCert) : subj);
            ::X509_NAME_free(subj);

            X509* ctxIssuer = issuerCert ? issuerCert : x;
            addX509Ext(ctxIssuer,
                       x,
                       NID_basic_constraints,
                       isCa ? "critical,CA:TRUE" : "critical,CA:FALSE");
            addX509Ext(ctxIssuer,
                       x,
                       NID_key_usage,
                       isCa ? "critical,keyCertSign,cRLSign"
                            : "critical,digitalSignature,keyEncipherment");
            addX509Ext(ctxIssuer, x, NID_subject_key_identifier, "hash");
            if (!isCa && issuerCert) {
                addX509Ext(ctxIssuer, x, NID_authority_key_identifier, "keyid:always,issuer");
            }
            if (san) {
                addX509Ext(ctxIssuer, x, NID_subject_alt_name, san);
            }
            if (eku) {
                addX509Ext(ctxIssuer, x, NID_ext_key_usage, eku);
            }
            if (::X509_sign(x, issuerKey, ::EVP_sha256()) == 0) {
                ::X509_free(x);
                return nullptr;
            }
            return x;
        };

        EVP_PKEY* caKey = ::EVP_RSA_gen(2048);
        EVP_PKEY* srvKey = ::EVP_RSA_gen(2048);
        EVP_PKEY* cliKey = ::EVP_RSA_gen(2048);
        EVP_PKEY* badKey = ::EVP_RSA_gen(2048);
        X509* caCert =
            caKey ? makeCert(caKey, caKey, nullptr, "cgs-test-ca", 1, true, nullptr, nullptr)
                  : nullptr;
        X509* srvCert = (caCert && srvKey) ? makeCert(srvKey,
                                                      caKey,
                                                      caCert,
                                                      "localhost",
                                                      2,
                                                      false,
                                                      "DNS:localhost,IP:127.0.0.1",
                                                      "serverAuth")
                                           : nullptr;
        X509* cliCert = (caCert && cliKey) ? makeCert(cliKey,
                                                      caKey,
                                                      caCert,
                                                      "cgs-test-client",
                                                      3,
                                                      false,
                                                      "DNS:cgs-test-client",
                                                      "clientAuth")
                                           : nullptr;
        X509* badCert = badKey ? makeCert(badKey,
                                          badKey,
                                          nullptr,
                                          "untrusted-client",
                                          4,
                                          false,
                                          "DNS:untrusted-client",
                                          "clientAuth")
                               : nullptr;

        bool wrote = caCert && srvCert && cliCert && badCert;
        if (wrote) {
            if (FILE* f = std::fopen(bundle.caCertPath.c_str(), "wb")) {
                wrote = (::PEM_write_X509(f, caCert) == 1);
                std::fclose(f);
            } else {
                wrote = false;
            }
        }
        wrote = wrote &&
                writePemKeyAndCert(srvKey, srvCert, bundle.serverKeyPath, bundle.serverCertPath);
        wrote = wrote &&
                writePemKeyAndCert(cliKey, cliCert, bundle.clientKeyPath, bundle.clientCertPath);
        wrote = wrote && writePemKeyAndCert(
                             badKey, badCert, bundle.untrustedKeyPath, bundle.untrustedCertPath);

        if (caCert)
            ::X509_free(caCert);
        if (srvCert)
            ::X509_free(srvCert);
        if (cliCert)
            ::X509_free(cliCert);
        if (badCert)
            ::X509_free(badCert);
        if (caKey)
            ::EVP_PKEY_free(caKey);
        if (srvKey)
            ::EVP_PKEY_free(srvKey);
        if (cliKey)
            ::EVP_PKEY_free(cliKey);
        if (badKey)
            ::EVP_PKEY_free(badKey);

        if (!wrote) {
            return std::nullopt;
        }
        return bundle;
    }
};

}  // namespace

TEST(DistributedMeshIntegrationTest, ServiceRpcStrictMtlsAndFailClosedStartup) {
    auto bundleOpt = StrictMtlsTestBundle::generate();
    ASSERT_TRUE(bundleOpt.has_value());
    const auto& bundle = *bundleOpt;

    // 1. Fail-closed startup when autoGenerateSelfSigned == false without cert files.
    {
        ServiceRpcServerConfig noCertCfg;
        noCertCfg.serviceName = "mtls-failclosed-test";
        noCertCfg.bindAddress = "127.0.0.1";
        noCertCfg.port = 0;
        noCertCfg.tls.autoGenerateSelfSigned = false;
        ServiceRpcServer srv(std::move(noCertCfg));
        auto res = srv.start();
        ASSERT_TRUE(res.is_err());
        EXPECT_EQ(errorCode(res.error()), ErrorCode::TlsCertificateInvalid);
    }

    // 2. Fail-closed startup when verifyPeer == true without caPath.
    {
        ServiceRpcServerConfig noCaCfg;
        noCaCfg.serviceName = "mtls-missing-ca-test";
        noCaCfg.bindAddress = "127.0.0.1";
        noCaCfg.port = 0;
        noCaCfg.tls.certPath = bundle.serverCertPath;
        noCaCfg.tls.keyPath = bundle.serverKeyPath;
        noCaCfg.tls.verifyPeer = true;
        noCaCfg.tls.autoGenerateSelfSigned = false;
        ServiceRpcServer srv(std::move(noCaCfg));
        auto res = srv.start();
        ASSERT_TRUE(res.is_err());
        EXPECT_EQ(errorCode(res.error()), ErrorCode::TlsCertificateInvalid);
    }

    // 3. Strict mTLS server accepting CA-signed clients and rejecting untrusted/anonymous clients.
    ServiceRpcServerConfig srvCfg;
    srvCfg.serviceName = "mtls-strict-test";
    srvCfg.bindAddress = "127.0.0.1";
    srvCfg.port = 0;
    srvCfg.tls.caPath = bundle.caCertPath;
    srvCfg.tls.certPath = bundle.serverCertPath;
    srvCfg.tls.keyPath = bundle.serverKeyPath;
    srvCfg.tls.verifyPeer = true;
    srvCfg.tls.autoGenerateSelfSigned = false;

    ServiceRpcServer server(std::move(srvCfg));
    server.registerUnary(
        "/cgs.test.Echo/Ping",
        [](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            kcenon::container::value_container resp;
            resp.set("msg", std::string("pong"));
            (void)req;
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });
    auto srvStartRes = server.start();
    ASSERT_TRUE(srvStartRes.is_ok()) << srvStartRes.error().message;
    const uint16_t port = server.boundPort();
    ASSERT_GT(port, 0u);

    // 3a. Trusted client with CA-signed cert succeeds.
    {
        ServiceRpcClientConfig okCliCfg;
        okCliCfg.clientId = "trusted-mtls-client";
        okCliCfg.endpoints = {RpcEndpoint{"127.0.0.1", port}};
        okCliCfg.tls.caPath = bundle.caCertPath;
        okCliCfg.tls.certPath = bundle.clientCertPath;
        okCliCfg.tls.keyPath = bundle.clientKeyPath;
        okCliCfg.tls.serverName = "localhost";
        okCliCfg.timeout = std::chrono::milliseconds(3000);
        okCliCfg.enableCircuitBreaker = false;
        ServiceRpcClient okClient(std::move(okCliCfg));
        ASSERT_TRUE(okClient.connect().is_ok());
        kcenon::container::value_container req;
        auto callRes = okClient.callUnary("/cgs.test.Echo/Ping", req);
        ASSERT_TRUE(callRes.is_ok()) << callRes.error().message;
        okClient.disconnect();
    }

    // 3b. Client without client certificate fails mTLS handshake / call.
    {
        ServiceRpcClientConfig anonCfg;
        anonCfg.clientId = "anonymous-tls-client";
        anonCfg.endpoints = {RpcEndpoint{"127.0.0.1", port}};
        anonCfg.tls.caPath = bundle.caCertPath;
        anonCfg.tls.serverName = "localhost";
        anonCfg.timeout = std::chrono::milliseconds(1500);
        anonCfg.enableCircuitBreaker = false;
        anonCfg.autoReconnect = false;
        ServiceRpcClient anonClient(std::move(anonCfg));
        auto connRes = anonClient.connect();
        bool rejected = connRes.is_err();
        if (!rejected) {
            kcenon::container::value_container req;
            auto callRes = anonClient.callUnary("/cgs.test.Echo/Ping", req);
            rejected = callRes.is_err();
        }
        EXPECT_TRUE(rejected);
        anonClient.disconnect();
    }

    // 3c. Client presenting self-signed cert not signed by cluster CA fails mTLS handshake / call.
    {
        ServiceRpcClientConfig badCfg;
        badCfg.clientId = "untrusted-mtls-client";
        badCfg.endpoints = {RpcEndpoint{"127.0.0.1", port}};
        badCfg.tls.caPath = bundle.caCertPath;
        badCfg.tls.certPath = bundle.untrustedCertPath;
        badCfg.tls.keyPath = bundle.untrustedKeyPath;
        badCfg.tls.serverName = "localhost";
        badCfg.timeout = std::chrono::milliseconds(1500);
        badCfg.enableCircuitBreaker = false;
        badCfg.autoReconnect = false;
        ServiceRpcClient badClient(std::move(badCfg));
        auto connRes = badClient.connect();
        bool rejected = connRes.is_err();
        if (!rejected) {
            kcenon::container::value_container req;
            auto callRes = badClient.callUnary("/cgs.test.Echo/Ping", req);
            rejected = callRes.is_err();
        }
        EXPECT_TRUE(rejected);
        badClient.disconnect();
    }

    server.stop();
}
