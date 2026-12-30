/// @file network_throughput_test.cpp
/// @brief Throughput benchmark for GameNetworkManager (SDS-MOD-004).
///
/// Measures message dispatch throughput using one-way send over TCP loopback.
/// The server-side handler counts received messages (avoids TCP coalescing
/// issues that affect echo-based counting on the client side).
/// Acceptance criterion: >= 305,000 msg/sec.

#include "cgs/foundation/game_network_manager.hpp"
#include "cgs/foundation/network_adapter.hpp"

#include <gtest/gtest.h>

// kcenon client facades
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <iomanip>
#include <iostream>
#include <kcenon/network/facade/tcp_facade.h>
#include <kcenon/network/interfaces/connection_observer.h>
#include <kcenon/network/interfaces/i_protocol_client.h>
#include <kcenon/network/result.h>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace cgs::foundation;
using namespace kcenon::network;

namespace {

constexpr uint16_t kBenchmarkPort = 19010;
constexpr uint16_t kBenchOpcode = 0x01;
constexpr auto kConnectTimeout = std::chrono::seconds(5);
constexpr auto kStartupDelay = std::chrono::milliseconds(200);

// Number of messages for benchmark
constexpr std::size_t kWarmupCount = 1000;
constexpr std::size_t kBenchmarkCount = 100000;
// Keep unacknowledged bytes well under kcenon::network's 1 MiB per-connection
// send_queue ceiling while preserving deep pipelining.
constexpr std::size_t kMaxInFlightFrames = 8192;

// Minimum acceptable throughput (msg/sec)
constexpr double kMinThroughput = 305000.0;

struct ClientSendState {
    std::atomic<std::size_t> backpressureDrops{0};
    std::atomic<int> unexpectedError{0};
};

bool sendSingleWithBackpressureRetry(
    const std::shared_ptr<interfaces::i_protocol_client>& client,
    const std::vector<uint8_t>& wireData,
    ClientSendState& state,
    std::chrono::steady_clock::time_point deadline) {
    uint32_t retries = 0;
    for (;;) {
        const int asyncErr = state.unexpectedError.load(std::memory_order_relaxed);
        if (asyncErr != 0) {
            ADD_FAILURE() << "Unexpected async TCP client error: " << asyncErr;
            return false;
        }

        auto copy = wireData;
        auto res = client->send(std::move(copy));
        if (res.is_ok()) {
            return true;
        }

        if (res.error().code != kcenon::network::error_code::backpressure_saturated) {
            ADD_FAILURE() << "Unexpected TCP send error (" << res.error().code
                          << "): " << res.error().message;
            return false;
        }

        if (std::chrono::steady_clock::now() >= deadline) {
            ADD_FAILURE() << "Timed out waiting for TCP backpressure to clear";
            return false;
        }

        ++retries;
        if ((retries & 63u) == 0u) {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        } else {
            std::this_thread::yield();
        }
    }
}

bool sendBatchAndAwait(const std::shared_ptr<interfaces::i_protocol_client>& client,
                       const std::vector<uint8_t>& wireData,
                       std::size_t batchCount,
                       std::size_t baseReceivedCount,
                       const std::atomic<std::size_t>& serverRecvCount,
                       std::mutex& countMutex,
                       std::condition_variable& countCV,
                       ClientSendState& state,
                       std::chrono::steady_clock::duration timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const std::size_t targetCount = baseReceivedCount + batchCount;
    std::size_t sentCount = 0;

    auto drainDropped = [&]() {
        const auto dropped = state.backpressureDrops.exchange(0, std::memory_order_relaxed);
        if (dropped > 0) {
            sentCount = (sentCount > dropped) ? (sentCount - dropped) : 0;
        }
        return dropped > 0;
    };

    while (serverRecvCount.load(std::memory_order_relaxed) < targetCount) {
        drainDropped();

        if (sentCount < batchCount) {
            const auto currentTotal = serverRecvCount.load(std::memory_order_relaxed);
            const auto recvInBatch =
                (currentTotal > baseReceivedCount) ? (currentTotal - baseReceivedCount) : 0;
            if (sentCount > recvInBatch && (sentCount - recvInBatch) >= kMaxInFlightFrames) {
                std::this_thread::yield();
            } else {
                if (!sendSingleWithBackpressureRetry(client, wireData, state, deadline)) {
                    return false;
                }
                ++sentCount;
                continue;
            }
        } else {
            std::unique_lock<std::mutex> lock(countMutex);
            (void)countCV.wait_for(lock, std::chrono::milliseconds(5), [&] {
                return serverRecvCount.load(std::memory_order_relaxed) >= targetCount ||
                       state.backpressureDrops.load(std::memory_order_relaxed) > 0 ||
                       state.unexpectedError.load(std::memory_order_relaxed) != 0;
            });
        }

        if (const int asyncErr = state.unexpectedError.load(std::memory_order_relaxed);
            asyncErr != 0) {
            ADD_FAILURE() << "Unexpected async TCP client error: " << asyncErr;
            return false;
        }

        if (std::chrono::steady_clock::now() >= deadline) {
            const auto currentTotal = serverRecvCount.load(std::memory_order_relaxed);
            const auto recvInBatch =
                (currentTotal > baseReceivedCount) ? (currentTotal - baseReceivedCount) : 0;
            ADD_FAILURE() << "Timed out. Server received " << recvInBatch << "/" << batchCount;
            return false;
        }
    }

    return true;
}

}  // anonymous namespace

// ===========================================================================
// Benchmark Fixture
// ===========================================================================

class NetworkThroughputTest : public ::testing::Test {
protected:
    void SetUp() override { mgr_ = std::make_unique<GameNetworkManager>(); }

    void TearDown() override {
        if (mgr_) {
            mgr_->stopAll();
        }
    }

    std::unique_ptr<GameNetworkManager> mgr_;
};

// ===========================================================================
// TCP Throughput Benchmark (server-side counting)
// ===========================================================================

TEST_F(NetworkThroughputTest, TCPMessageThroughput) {
    // Server-side counter: counts messages dispatched by the handler.
    // This avoids TCP stream coalescing issues (multiple serialized
    // messages delivered in a single on_receive callback).
    std::atomic<std::size_t> serverRecvCount{0};
    std::mutex countMutex;
    std::condition_variable countCV;

    mgr_->registerHandler(kBenchOpcode, [&](SessionId /*sid*/, const NetworkMessage& /*msg*/) {
        auto prev = serverRecvCount.fetch_add(1, std::memory_order_relaxed);
        // Notify at strategic points to reduce CV overhead
        auto current = prev + 1;
        if (current == kWarmupCount || current == kWarmupCount + kBenchmarkCount) {
            std::lock_guard<std::mutex> lock(countMutex);
            countCV.notify_all();
        }
    });

    auto listenResult = mgr_->listen(kBenchmarkPort, Protocol::TCP);
    ASSERT_TRUE(listenResult.is_ok()) << "Failed to listen on port " << kBenchmarkPort;

    std::this_thread::sleep_for(kStartupDelay);

    // Create client with auto_start disabled so observer is attached first.
    facade::tcp_facade::client_config clientCfg{};
    clientCfg.host = "127.0.0.1";
    clientCfg.port = kBenchmarkPort;
    clientCfg.client_id = "bench-client";
    clientCfg.auto_start = false;
    auto clientRes = facade::tcp_facade::create_client(clientCfg);
    ASSERT_TRUE(clientRes.is_ok()) << "Failed to create TCP client";
    auto client = clientRes.value();

    // Attach observer before starting connection
    std::promise<void> connectedPromise;
    auto connectedFuture = connectedPromise.get_future();
    std::once_flag connectedOnce;
    ClientSendState sendState;

    auto adapter = std::make_shared<interfaces::callback_adapter>();
    adapter
        ->on_connected(
            [&]() { std::call_once(connectedOnce, [&] { connectedPromise.set_value(); }); })
        .on_receive([](std::span<const uint8_t> /*data*/) {})
        .on_disconnected([](std::optional<std::string_view> /*reason*/) {})
        .on_error([&](std::error_code ec) {
            if (ec.value() == kcenon::network::error_code::backpressure_saturated) {
                sendState.backpressureDrops.fetch_add(1, std::memory_order_relaxed);
            } else if (ec) {
                sendState.unexpectedError.store(ec.value(), std::memory_order_relaxed);
            }
        });

    client->set_observer(adapter);
    auto startRes = client->start("127.0.0.1", kBenchmarkPort);
    ASSERT_TRUE(startRes.is_ok()) << "Failed to start TCP client";

    // Wait for connection (handle race if already connected)
    if (!client->is_connected()) {
        ASSERT_EQ(connectedFuture.wait_for(kConnectTimeout), std::future_status::ready)
            << "Connection timed out";
    }

    // Build a small payload (~64 bytes total wire size)
    NetworkMessage msg;
    msg.opcode = kBenchOpcode;
    msg.payload.resize(58, 0xAB);  // 6 header + 58 payload = 64 bytes total
    auto wireData = msg.serialize();

    // ── Warmup phase ─────────────────────────────────────────────────────────
    ASSERT_TRUE(sendBatchAndAwait(client,
                                  wireData,
                                  kWarmupCount,
                                  0,
                                  serverRecvCount,
                                  countMutex,
                                  countCV,
                                  sendState,
                                  std::chrono::seconds(10)));

    // ── Benchmark phase ──────────────────────────────────────────────────────
    serverRecvCount.store(kWarmupCount, std::memory_order_relaxed);
    sendState.backpressureDrops.store(0, std::memory_order_relaxed);

    auto start = std::chrono::high_resolution_clock::now();

    ASSERT_TRUE(sendBatchAndAwait(client,
                                  wireData,
                                  kBenchmarkCount,
                                  kWarmupCount,
                                  serverRecvCount,
                                  countMutex,
                                  countCV,
                                  sendState,
                                  std::chrono::seconds(30)));

    auto end = std::chrono::high_resolution_clock::now();
    auto elapsed = std::chrono::duration<double>(end - start);

    // Throughput: messages dispatched per second (send + server-side dispatch)
    double throughput = static_cast<double>(kBenchmarkCount) / elapsed.count();

    // Report results
    std::cout << "\n"
              << "┌─────────────────────────────────────────┐\n"
              << "│  Network Throughput Benchmark Results    │\n"
              << "├─────────────────────────────────────────┤\n"
              << "│  Messages:     " << std::setw(10) << kBenchmarkCount << " dispatched   │\n"
              << "│  Payload:      " << std::setw(10) << wireData.size() << " bytes        │\n"
              << "│  Elapsed:      " << std::setw(10) << std::fixed << std::setprecision(3)
              << elapsed.count() << " sec          │\n"
              << "│  Throughput:   " << std::setw(10) << std::fixed << std::setprecision(0)
              << throughput << " msg/sec      │\n"
              << "│  Requirement:  " << std::setw(10) << std::fixed << std::setprecision(0)
              << kMinThroughput << " msg/sec      │\n"
              << "│  Status:       " << std::setw(10)
              << (throughput >= kMinThroughput ? "PASS" : "FAIL") << "               │\n"
              << "└─────────────────────────────────────────┘\n"
              << std::endl;

    EXPECT_GE(throughput, kMinThroughput)
        << "Throughput " << throughput << " msg/sec is below the required " << kMinThroughput
        << " msg/sec";

    (void)client->stop();
}
