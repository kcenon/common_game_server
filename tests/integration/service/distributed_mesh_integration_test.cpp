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
#include "cgs/service/auth_server.hpp"
#include "cgs/service/dbproxy_grpc.hpp"
#include "cgs/service/dbproxy_server.hpp"
#include "cgs/service/game_grpc.hpp"
#include "cgs/service/game_server.hpp"
#include "cgs/service/gateway_network_runtime.hpp"
#include "cgs/service/gateway_server.hpp"
#include "cgs/service/lobby_grpc.hpp"
#include "cgs/service/lobby_server.hpp"
#include "cgs/service/service_rpc.hpp"
#include "cgs/service/token_store.hpp"
#include "cgs/service/user_repository.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <kcenon/network/facade/quic_facade.h>
#include <kcenon/network/facade/tcp_facade.h>
#include <kcenon/network/interfaces/connection_observer.h>
#include <kcenon/network/interfaces/i_protocol_client.h>
#include <kcenon/network/transport_security.h>
#include <memory>
#include <mutex>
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
