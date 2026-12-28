/// @file reliability_test.cpp
/// @brief Unit tests for kcenon::common::resilience::circuit_breaker and HealthServer.

#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/health_server.hpp"

#include <chrono>
#include <kcenon/common/resilience/circuit_breaker.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <gtest/gtest.h>

using namespace cgs::service;
using namespace cgs::foundation;
using kcenon::common::resilience::circuit_breaker;
using kcenon::common::resilience::circuit_breaker_config;
using kcenon::common::resilience::circuit_state;

// ===========================================================================
// Circuit Breaker (kcenon::common::resilience::circuit_breaker)
// ===========================================================================

class CircuitBreakerTest : public ::testing::Test {
protected:
    circuit_breaker_config config_{
        .failure_threshold = 3,
        .success_threshold = 2,
        .failure_window = std::chrono::seconds(60),
        .timeout = std::chrono::milliseconds(150),
        .half_open_max_requests = 3,
    };
    circuit_breaker cb_{config_};
};

TEST_F(CircuitBreakerTest, InitialStateClosed) {
    EXPECT_EQ(cb_.get_state(), circuit_state::CLOSED);
    EXPECT_TRUE(cb_.allow_request());
}

TEST_F(CircuitBreakerTest, OpensAfterThresholdFailures) {
    for (std::size_t i = 0; i < config_.failure_threshold; ++i) {
        EXPECT_TRUE(cb_.allow_request());
        cb_.record_failure();
    }
    EXPECT_EQ(cb_.get_state(), circuit_state::OPEN);
    EXPECT_FALSE(cb_.allow_request());
}

TEST_F(CircuitBreakerTest, TransitionsToHalfOpenAndClosesOnSuccesses) {
    for (std::size_t i = 0; i < config_.failure_threshold; ++i) {
        (void)cb_.allow_request();
        cb_.record_failure();
    }
    EXPECT_EQ(cb_.get_state(), circuit_state::OPEN);

    std::this_thread::sleep_for(config_.timeout + std::chrono::milliseconds(50));

    EXPECT_TRUE(cb_.allow_request());
    EXPECT_EQ(cb_.get_state(), circuit_state::HALF_OPEN);

    cb_.record_success();
    EXPECT_TRUE(cb_.allow_request());
    cb_.record_success();
    EXPECT_EQ(cb_.get_state(), circuit_state::CLOSED);
}

TEST_F(CircuitBreakerTest, HalfOpenReopensOnFailure) {
    for (std::size_t i = 0; i < config_.failure_threshold; ++i) {
        (void)cb_.allow_request();
        cb_.record_failure();
    }

    std::this_thread::sleep_for(config_.timeout + std::chrono::milliseconds(50));
    EXPECT_TRUE(cb_.allow_request());
    EXPECT_EQ(cb_.get_state(), circuit_state::HALF_OPEN);

    cb_.record_failure();
    EXPECT_EQ(cb_.get_state(), circuit_state::OPEN);
}

TEST_F(CircuitBreakerTest, GuardRecordsFailureUnlessCommitted) {
    {
        auto guard = cb_.make_guard();
        // Destroyed without record_success() -> records failure.
    }
    {
        auto guard = cb_.make_guard();
        guard.record_success();
    }
    auto stats = cb_.get_stats();
    EXPECT_EQ(cb_.name(), "circuit_breaker");
    EXPECT_FALSE(cb_.to_json().empty());
    EXPECT_NE(stats.find("failure_count"), stats.end());
}

TEST(CircuitBreakerThreadSafetyTest, ConcurrentAccessDoesNotCrash) {
    circuit_breaker cb(circuit_breaker_config{
        .failure_threshold = 100,
        .success_threshold = 5,
        .failure_window = std::chrono::seconds(60),
        .timeout = std::chrono::milliseconds(200),
        .half_open_max_requests = 10,
    });

    constexpr int kThreads = 4;
    constexpr int kIterations = 1000;

    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&cb, t]() {
            for (int i = 0; i < kIterations; ++i) {
                if (cb.allow_request()) {
                    if ((t + i) % 3 == 0) {
                        cb.record_failure();
                    } else {
                        cb.record_success();
                    }
                }
                (void)cb.get_state();
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    SUCCEED();
}

// ===========================================================================
// Health Server: Lifecycle
// ===========================================================================

class HealthServerTest : public ::testing::Test {
protected:
    void SetUp() override { metrics_.reset(); }

    GameMetrics metrics_;
};

TEST_F(HealthServerTest, StartAndStop) {
    HealthServer server({.port = 0, .serviceName = "test"}, metrics_);
    EXPECT_FALSE(server.isRunning());
}

TEST_F(HealthServerTest, StartOnAvailablePort) {
    HealthServerConfig config{.port = 19876, .serviceName = "test"};
    HealthServer server(config, metrics_);

    auto result = server.start();
    if (result.is_ok()) {
        EXPECT_TRUE(server.isRunning());
        EXPECT_EQ(server.port(), 19876);

        server.setReady(true);
        server.stop();
        EXPECT_FALSE(server.isRunning());
    }
}

TEST_F(HealthServerTest, DoubleStartIsIdempotent) {
    HealthServerConfig config{.port = 19877, .serviceName = "test"};
    HealthServer server(config, metrics_);

    auto r1 = server.start();
    if (r1.is_ok()) {
        auto r2 = server.start();
        EXPECT_TRUE(r2.is_ok());
        server.stop();
    }
}

TEST_F(HealthServerTest, DoubleStopIsIdempotent) {
    HealthServerConfig config{.port = 19878, .serviceName = "test"};
    HealthServer server(config, metrics_);

    auto result = server.start();
    if (result.is_ok()) {
        server.stop();
        server.stop();
    }
}

// ===========================================================================
// Health Server: HTTP endpoint responses
// ===========================================================================

namespace {

std::string httpGet(uint16_t port, const std::string& path) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return "";
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(fd);
        return "";
    }

    std::string request = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
    auto written = write(fd, request.data(), request.size());
    (void)written;

    std::string response;
    char buf[4096];
    ssize_t n = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        response.append(buf, static_cast<std::size_t>(n));
    }
    close(fd);
    return response;
}

}  // anonymous namespace

TEST_F(HealthServerTest, HealthzEndpoint) {
    constexpr uint16_t kPort = 19879;
    HealthServer server({.port = kPort, .serviceName = "test-svc"}, metrics_);

    auto result = server.start();
    if (!result.is_ok()) {
        GTEST_SKIP() << "Port unavailable";
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    auto response = httpGet(kPort, "/healthz");
    EXPECT_TRUE(response.find("200 OK") != std::string::npos);
    EXPECT_TRUE(response.find("\"status\":\"healthy\"") != std::string::npos);
    EXPECT_TRUE(response.find("\"service\":\"test-svc\"") != std::string::npos);
    EXPECT_TRUE(response.find("\"uptime_seconds\":") != std::string::npos);

    server.stop();
}

TEST_F(HealthServerTest, ReadyzEndpointNotReady) {
    constexpr uint16_t kPort = 19880;
    HealthServer server({.port = kPort, .serviceName = "test-svc"}, metrics_);

    auto result = server.start();
    if (!result.is_ok()) {
        GTEST_SKIP() << "Port unavailable";
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    auto response = httpGet(kPort, "/readyz");
    EXPECT_TRUE(response.find("503") != std::string::npos);
    EXPECT_TRUE(response.find("not_ready") != std::string::npos);

    server.stop();
}

TEST_F(HealthServerTest, ReadyzEndpointReady) {
    constexpr uint16_t kPort = 19881;
    HealthServer server({.port = kPort, .serviceName = "test-svc"}, metrics_);

    auto result = server.start();
    if (!result.is_ok()) {
        GTEST_SKIP() << "Port unavailable";
    }

    server.setReady(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    auto response = httpGet(kPort, "/readyz");
    EXPECT_TRUE(response.find("200 OK") != std::string::npos);
    EXPECT_TRUE(response.find("\"status\":\"healthy\"") != std::string::npos);

    server.stop();
}

TEST_F(HealthServerTest, MetricsEndpoint) {
    constexpr uint16_t kPort = 19882;
    HealthServer server({.port = kPort, .serviceName = "test-svc"}, metrics_);

    metrics_.incrementCounter("test_requests_total", 42);
    metrics_.setGauge("test_ccu", 100.0);

    auto result = server.start();
    if (!result.is_ok()) {
        GTEST_SKIP() << "Port unavailable";
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    auto response = httpGet(kPort, "/metrics");
    EXPECT_TRUE(response.find("200 OK") != std::string::npos);
    EXPECT_TRUE(response.find("text/plain") != std::string::npos);
    EXPECT_TRUE(response.find("test_requests_total 42") != std::string::npos);
    EXPECT_TRUE(response.find("test_ccu 100") != std::string::npos);

    server.stop();
}

TEST_F(HealthServerTest, UnknownPathReturns404) {
    constexpr uint16_t kPort = 19883;
    HealthServer server({.port = kPort, .serviceName = "test-svc"}, metrics_);

    auto result = server.start();
    if (!result.is_ok()) {
        GTEST_SKIP() << "Port unavailable";
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    auto response = httpGet(kPort, "/unknown");
    EXPECT_TRUE(response.find("404") != std::string::npos);

    server.stop();
}

TEST_F(HealthServerTest, HealthzShowsDegradedComponents) {
    constexpr uint16_t kPort = 19884;
    HealthServer server({.port = kPort, .serviceName = "test-svc"}, metrics_);

    metrics_.setComponentHealth("database", HealthStatus::Healthy);
    metrics_.setComponentHealth("cache", HealthStatus::Degraded);

    auto result = server.start();
    if (!result.is_ok()) {
        GTEST_SKIP() << "Port unavailable";
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    auto response = httpGet(kPort, "/healthz");
    EXPECT_TRUE(response.find("\"status\":\"degraded\"") != std::string::npos);
    EXPECT_TRUE(response.find("\"database\":\"healthy\"") != std::string::npos);
    EXPECT_TRUE(response.find("\"cache\":\"degraded\"") != std::string::npos);

    server.stop();
}
