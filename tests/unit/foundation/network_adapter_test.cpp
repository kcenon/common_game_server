#include "cgs/foundation/network_adapter.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_network_manager.hpp"
#include "cgs/foundation/game_result.hpp"
#include "cgs/foundation/signal.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace cgs::foundation;

// ===========================================================================
// ErrorCode: Network subsystem lookup
// ===========================================================================

TEST(NetworkErrorCodeTest, SubsystemLookup) {
    EXPECT_EQ(errorSubsystem(ErrorCode::NetworkError), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::ConnectionFailed), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::ConnectionLost), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::Timeout), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::SendFailed), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::ListenFailed), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::SessionNotFound), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::InvalidMessage), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::BackpressureSaturated), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::RpcError), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::RpcUnavailable), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::RpcTimeout), "Network");
}

TEST(NetworkErrorCodeTest, ErrorInfoSubsystem) {
    auto err = makeError(ErrorCode::SendFailed, "test");
    EXPECT_EQ(err.module, "Network");
}

// ===========================================================================
// Signal: basic connect / emit / disconnect
// ===========================================================================

TEST(SignalTest, ConnectAndEmit) {
    Signal<int> sig;
    int received = 0;
    auto id = sig.connect([&](int val) { received = val; });

    sig.emit(42);
    EXPECT_EQ(received, 42);

    sig.disconnect(id);
    sig.emit(99);
    EXPECT_EQ(received, 42);  // Should not change after disconnect
}

TEST(SignalTest, MultipleSlots) {
    Signal<int> sig;
    int sum = 0;
    sig.connect([&](int v) { sum += v; });
    sig.connect([&](int v) { sum += v * 10; });

    sig.emit(3);
    EXPECT_EQ(sum, 33);  // 3 + 30
}

TEST(SignalTest, MultipleArgs) {
    Signal<int, std::string> sig;
    int gotInt = 0;
    std::string gotStr;

    sig.connect([&](int i, const std::string& s) {
        gotInt = i;
        gotStr = s;
    });

    sig.emit(7, "hello");
    EXPECT_EQ(gotInt, 7);
    EXPECT_EQ(gotStr, "hello");
}

TEST(SignalTest, EmptySignalNoOp) {
    Signal<int> sig;
    sig.emit(42);  // Should not crash
    EXPECT_EQ(sig.slotCount(), 0u);
}

TEST(SignalTest, DisconnectInvalidId) {
    Signal<int> sig;
    sig.disconnect(999);  // Should not crash
}

TEST(SignalTest, SlotCount) {
    Signal<int> sig;
    EXPECT_EQ(sig.slotCount(), 0u);

    auto id1 = sig.connect([](int) {});
    EXPECT_EQ(sig.slotCount(), 1u);

    auto id2 = sig.connect([](int) {});
    EXPECT_EQ(sig.slotCount(), 2u);

    sig.disconnect(id1);
    EXPECT_EQ(sig.slotCount(), 1u);

    sig.disconnect(id2);
    EXPECT_EQ(sig.slotCount(), 0u);
}

TEST(SignalTest, VoidSignal) {
    Signal<> sig;
    int count = 0;
    sig.connect([&]() { ++count; });
    sig.emit();
    sig.emit();
    EXPECT_EQ(count, 2);
}

TEST(SignalTest, MoveConstruction) {
    Signal<int> a;
    int received = 0;
    a.connect([&](int v) { received = v; });

    Signal<int> b(std::move(a));
    b.emit(55);
    EXPECT_EQ(received, 55);
}

// ===========================================================================
// Signal: thread safety
// ===========================================================================

TEST(SignalTest, ConcurrentEmit) {
    Signal<int> sig;
    std::atomic<int> total{0};

    constexpr int kSlots = 4;
    for (int i = 0; i < kSlots; ++i) {
        sig.connect([&](int v) { total.fetch_add(v, std::memory_order_relaxed); });
    }

    constexpr int kThreads = 8;
    constexpr int kEmitsPerThread = 100;

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kEmitsPerThread; ++i) {
                sig.emit(1);
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }

    EXPECT_EQ(total.load(), kSlots * kThreads * kEmitsPerThread);
}

TEST(SignalTest, ConcurrentConnectDisconnect) {
    Signal<int> sig;
    std::atomic<int> emitCount{0};

    constexpr int kThreads = 8;
    constexpr int kOpsPerThread = 50;

    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kOpsPerThread; ++i) {
                auto id =
                    sig.connect([&](int) { emitCount.fetch_add(1, std::memory_order_relaxed); });
                sig.emit(1);
                sig.disconnect(id);
            }
        });
    }

    for (auto& th : threads) {
        th.join();
    }

    // Just verify no crash/deadlock; count is non-deterministic
    EXPECT_GE(emitCount.load(), 0);
}

// ===========================================================================
// NetworkMessage: serialization roundtrip
// ===========================================================================

TEST(NetworkMessageTest, SerializeDeserializeRoundtrip) {
    NetworkMessage msg;
    msg.opcode = 0x1234;
    msg.payload = {0xDE, 0xAD, 0xBE, 0xEF};

    auto wire = msg.serialize();
    ASSERT_GE(wire.size(), 6u + 4u);  // header + payload

    auto parsed = NetworkMessage::deserialize(wire);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->opcode, 0x1234);
    EXPECT_EQ(parsed->payload, msg.payload);
}

TEST(NetworkMessageTest, EmptyPayload) {
    NetworkMessage msg;
    msg.opcode = 0x0001;
    // payload is empty

    auto wire = msg.serialize();
    EXPECT_EQ(wire.size(), 6u);  // 4 (length) + 2 (opcode)

    auto parsed = NetworkMessage::deserialize(wire);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->opcode, 0x0001);
    EXPECT_TRUE(parsed->payload.empty());
}

TEST(NetworkMessageTest, LargePayload) {
    NetworkMessage msg;
    msg.opcode = 0x00FF;
    msg.payload.resize(10000, 0xAB);

    auto wire = msg.serialize();
    auto parsed = NetworkMessage::deserialize(wire);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->opcode, 0x00FF);
    EXPECT_EQ(parsed->payload.size(), 10000u);
    EXPECT_EQ(parsed->payload[0], 0xAB);
    EXPECT_EQ(parsed->payload[9999], 0xAB);
}

TEST(NetworkMessageTest, TooShortFails) {
    std::vector<uint8_t> data = {0x00, 0x01};
    auto parsed = NetworkMessage::deserialize(data);
    EXPECT_FALSE(parsed.has_value());
}

TEST(NetworkMessageTest, InvalidLengthFails) {
    // Length field says 100, but we only have 6 bytes
    std::vector<uint8_t> data = {0x00, 0x00, 0x00, 0x64, 0x00, 0x01};
    auto parsed = NetworkMessage::deserialize(data);
    EXPECT_FALSE(parsed.has_value());
}

TEST(NetworkMessageTest, LengthTooSmallFails) {
    // Length field says 4 (less than minimum 6)
    std::vector<uint8_t> data = {0x00, 0x00, 0x00, 0x04, 0x00, 0x01};
    auto parsed = NetworkMessage::deserialize(data);
    EXPECT_FALSE(parsed.has_value());
}

TEST(NetworkMessageTest, ZeroOpcode) {
    NetworkMessage msg;
    msg.opcode = 0;
    msg.payload = {0x01};

    auto wire = msg.serialize();
    auto parsed = NetworkMessage::deserialize(wire);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->opcode, 0);
}

TEST(NetworkMessageTest, MaxOpcode) {
    NetworkMessage msg;
    msg.opcode = 0xFFFF;
    msg.payload = {0x42};

    auto wire = msg.serialize();
    auto parsed = NetworkMessage::deserialize(wire);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->opcode, 0xFFFF);
}

TEST(NetworkMessageTest, NetworkByteOrder) {
    NetworkMessage msg;
    msg.opcode = 0x0102;  // MSB=0x01, LSB=0x02
    msg.payload = {0xAA};

    auto wire = msg.serialize();
    // Total length = 7 → 0x00000007
    EXPECT_EQ(wire[0], 0x00);
    EXPECT_EQ(wire[1], 0x00);
    EXPECT_EQ(wire[2], 0x00);
    EXPECT_EQ(wire[3], 0x07);
    // Opcode 0x0102 → big-endian
    EXPECT_EQ(wire[4], 0x01);
    EXPECT_EQ(wire[5], 0x02);
    // Payload
    EXPECT_EQ(wire[6], 0xAA);
}

// ===========================================================================
// Protocol helpers
// ===========================================================================

TEST(ProtocolTest, ProtocolNames) {
    EXPECT_EQ(protocolName(Protocol::TCP), "TCP");
    EXPECT_EQ(protocolName(Protocol::UDP), "UDP");
    EXPECT_EQ(protocolName(Protocol::WebSocket), "WebSocket");
    EXPECT_EQ(protocolName(Protocol::QUIC), "QUIC");
    EXPECT_EQ(protocolName(Protocol::DTLS), "DTLS");
}

// ===========================================================================
// GameNetworkManager: construction and move
// ===========================================================================

TEST(GameNetworkManagerTest, DefaultConstruction) {
    GameNetworkManager mgr;
    EXPECT_EQ(mgr.sessionCount(), 0u);
}

TEST(GameNetworkManagerTest, MoveConstruction) {
    GameNetworkManager a;
    GameNetworkManager b(std::move(a));
    EXPECT_EQ(b.sessionCount(), 0u);
}

TEST(GameNetworkManagerTest, MoveAssignment) {
    GameNetworkManager a;
    GameNetworkManager b;
    b = std::move(a);
    EXPECT_EQ(b.sessionCount(), 0u);
}

// ===========================================================================
// GameNetworkManager: handler registration
// ===========================================================================

TEST(GameNetworkManagerTest, RegisterUnregisterHandler) {
    GameNetworkManager mgr;
    bool called = false;
    mgr.registerHandler(0x01, [&](SessionId, const NetworkMessage&) { called = true; });
    mgr.unregisterHandler(0x01);
    // No crash
}

// ===========================================================================
// GameNetworkManager: send to invalid session
// ===========================================================================

TEST(GameNetworkManagerTest, SendToInvalidSessionFails) {
    GameNetworkManager mgr;
    NetworkMessage msg;
    msg.opcode = 0x01;
    auto result = mgr.send(SessionId(999), msg);
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::SessionNotFound);
}

// ===========================================================================
// GameNetworkManager: stop non-running server
// ===========================================================================

TEST(GameNetworkManagerTest, StopNonRunningServerFails) {
    GameNetworkManager mgr;
    auto result = mgr.stop(Protocol::TCP);
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::NotFound);
}

// ===========================================================================
// GameNetworkManager: broadcast with no sessions
// ===========================================================================

TEST(GameNetworkManagerTest, BroadcastNoSessions) {
    GameNetworkManager mgr;
    NetworkMessage msg;
    msg.opcode = 0x01;
    auto result = mgr.broadcast(msg);
    EXPECT_TRUE(result.is_ok());  // No sessions, but not an error
}

// ===========================================================================
// GameNetworkManager: close invalid session (no-op)
// ===========================================================================

TEST(GameNetworkManagerTest, CloseInvalidSessionIsNoOp) {
    GameNetworkManager mgr;
    mgr.close(SessionId(12345));  // Should not crash
}

// ===========================================================================
// GameNetworkManager: session info for invalid session
// ===========================================================================

TEST(GameNetworkManagerTest, SessionInfoForInvalidSession) {
    GameNetworkManager mgr;
    auto info = mgr.sessionInfo(SessionId(999));
    EXPECT_FALSE(info.has_value());
}

// ===========================================================================
// GameNetworkManager: stopAll with no servers
// ===========================================================================

TEST(GameNetworkManagerTest, StopAllNoServers) {
    GameNetworkManager mgr;
    mgr.stopAll();  // Should not crash
}

// ===========================================================================
// GameNetworkManager: double listen on same protocol
// ===========================================================================
// Note: This test would require actual network I/O to fully validate.
// For unit testing, we verify the "already exists" guard on the second call
// without actually starting a server (the first listen may fail due to
// missing ASIO context, but the AlreadyExists path is still exercised).

// ===========================================================================
// TlsConfig: validation
// ===========================================================================

TEST(TlsConfigTest, ValidConfig) {
    TlsConfig cfg;
    cfg.certPath = "/path/to/cert.pem";
    cfg.keyPath = "/path/to/key.pem";
    EXPECT_TRUE(cfg.isValid());
}

TEST(TlsConfigTest, MissingCertPath) {
    TlsConfig cfg;
    cfg.keyPath = "/path/to/key.pem";
    EXPECT_FALSE(cfg.isValid());
}

TEST(TlsConfigTest, MissingKeyPath) {
    TlsConfig cfg;
    cfg.certPath = "/path/to/cert.pem";
    EXPECT_FALSE(cfg.isValid());
}

TEST(TlsConfigTest, EmptyConfigIsInvalid) {
    TlsConfig cfg;
    EXPECT_FALSE(cfg.isValid());
}

TEST(TlsConfigTest, DefaultVerifyPeerIsFalse) {
    TlsConfig cfg;
    EXPECT_FALSE(cfg.verifyPeer);
}

// ===========================================================================
// GameNetworkManager: TLS listen (SRS-NFR-015)
// ===========================================================================

TEST(GameNetworkManagerTest, TlsListenRejectsUdp) {
    GameNetworkManager mgr;
    TlsConfig tls;
    tls.certPath = "/path/to/cert.pem";
    tls.keyPath = "/path/to/key.pem";

    auto result = mgr.listen(8443, Protocol::UDP, tls);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::TlsNotSupported);
}

TEST(GameNetworkManagerTest, TlsListenRejectsWebSocket) {
    GameNetworkManager mgr;
    TlsConfig tls;
    tls.certPath = "/path/to/cert.pem";
    tls.keyPath = "/path/to/key.pem";

    auto result = mgr.listen(8443, Protocol::WebSocket, tls);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::TlsNotSupported);
}

TEST(GameNetworkManagerTest, TlsListenRejectsInvalidConfig) {
    GameNetworkManager mgr;
    TlsConfig tls;  // Empty — invalid

    auto result = mgr.listen(8443, Protocol::TCP, tls);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::TlsCertificateInvalid);
}

TEST(GameNetworkManagerTest, TlsListenRejectsMissingCert) {
    GameNetworkManager mgr;
    TlsConfig tls;
    tls.keyPath = "/path/to/key.pem";  // certPath missing

    auto result = mgr.listen(8443, Protocol::TCP, tls);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::TlsCertificateInvalid);
}

TEST(GameNetworkManagerTest, TlsListenRejectsMissingKey) {
    GameNetworkManager mgr;
    TlsConfig tls;
    tls.certPath = "/path/to/cert.pem";  // keyPath missing

    auto result = mgr.listen(8443, Protocol::TCP, tls);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(result.error()), ErrorCode::TlsCertificateInvalid);
}

TEST(GameNetworkManagerTest, QuicAndDtlsRequireTls) {
    GameNetworkManager mgr;

    auto quicRes = mgr.listen(0, Protocol::QUIC);
    ASSERT_TRUE(quicRes.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(quicRes.error()), ErrorCode::TlsCertificateInvalid);

    auto dtlsRes = mgr.listen(0, Protocol::DTLS);
    ASSERT_TRUE(dtlsRes.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(dtlsRes.error()), ErrorCode::TlsCertificateInvalid);

    TlsConfig invalidTls;
    auto quicTlsRes = mgr.listen(0, Protocol::QUIC, invalidTls);
    ASSERT_TRUE(quicTlsRes.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(quicTlsRes.error()), ErrorCode::TlsCertificateInvalid);

    auto dtlsTlsRes = mgr.listen(0, Protocol::DTLS, invalidTls);
    ASSERT_TRUE(dtlsTlsRes.is_err());
    EXPECT_EQ(cgs::foundation::errorCode(dtlsTlsRes.error()), ErrorCode::TlsCertificateInvalid);
}

TEST(GameNetworkManagerTest, BackpressureAndDefaultHandlerControls) {
    GameNetworkManager mgr;
    EXPECT_EQ(mgr.maxPendingOutboundMessages(), 256u);
    mgr.setMaxPendingOutboundMessages(64u);
    EXPECT_EQ(mgr.maxPendingOutboundMessages(), 64u);
    EXPECT_EQ(mgr.pendingOutboundCount(SessionId(1)), 0u);
    EXPECT_EQ(mgr.totalPendingOutboundCount(), 0u);
    EXPECT_EQ(mgr.flushPendingOutbound(), 0u);
    EXPECT_EQ(mgr.boundPort(Protocol::TCP), 0u);
    EXPECT_EQ(mgr.boundPort(Protocol::QUIC), 0u);
    EXPECT_EQ(mgr.boundPort(Protocol::DTLS), 0u);

    mgr.setDefaultHandler([](SessionId, const NetworkMessage&) {});
}

TEST(GameNetworkManagerTest, ExtractPeerHostNormalizesFormats) {
    EXPECT_EQ(GameNetworkManager::extractPeerHost("tcp_srv-42@127.0.0.1:54321"), "127.0.0.1");
    EXPECT_EQ(GameNetworkManager::extractPeerHost("ws-7@[::1]:8081"), "::1");
    EXPECT_EQ(GameNetworkManager::extractPeerHost("srv-1@[2001:db8::1]:9000"), "2001:db8::1");
    EXPECT_EQ(GameNetworkManager::extractPeerHost("192.168.1.50:12345"), "192.168.1.50");
    EXPECT_EQ(GameNetworkManager::extractPeerHost("[fe80::1]:443"), "fe80::1");
    EXPECT_EQ(GameNetworkManager::extractPeerHost("::1"), "::1");
    EXPECT_EQ(GameNetworkManager::extractPeerHost("cgs_quic_server-q1"), "cgs_quic_server-q1");
    EXPECT_EQ(GameNetworkManager::extractPeerHost(""), "");
}

// ===========================================================================
// TLS error codes: subsystem lookup
// ===========================================================================

TEST(TlsErrorCodeTest, SubsystemIsNetwork) {
    EXPECT_EQ(errorSubsystem(ErrorCode::TlsHandshakeFailed), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::TlsCertificateInvalid), "Network");
    EXPECT_EQ(errorSubsystem(ErrorCode::TlsNotSupported), "Network");
}

// ===========================================================================
// Aggregate header test
// ===========================================================================

TEST(NetworkAdapterTest, AggregateHeaderIncludesAll) {
    // Verify that network_adapter.hpp includes both Signal and GameNetworkManager
    Signal<int> sig;
    GameNetworkManager mgr;
    EXPECT_EQ(sig.slotCount(), 0u);
    EXPECT_EQ(mgr.sessionCount(), 0u);
}
