/// @file reliability_test.cpp
/// @brief Unit tests for kcenon::common::resilience::circuit_breaker and HealthServer.

#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/health_server.hpp"

#include <chrono>
#include <kcenon/common/resilience/circuit_breaker.h>
#include <kcenon/network/facade/http_facade.h>
#include <string>
#include <thread>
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
// Health Server: HTTP endpoint responses (via kcenon::network::core::http_server)
// ===========================================================================

namespace {

kcenon::network::http::http_response httpGetResponse(uint16_t port, const std::string& path) {
    kcenon::network::facade::http_facade::client_config cfg;
    cfg.host = "127.0.0.1";
    cfg.port = port;
    cfg.timeout = std::chrono::milliseconds(5000);

    kcenon::network::http::http_request req;
    req.method = "GET";
    req.target = path;

    auto res = kcenon::network::facade::http_facade::send_request(cfg, req);
    EXPECT_TRUE(res.is_ok()) << (res.is_err() ? res.error().message : "");
    return res.is_ok() ? std::move(res.value()) : kcenon::network::http::http_response{};
}

}  // anonymous namespace

TEST_F(HealthServerTest, HealthzEndpoint) {
    HealthServerConfig cfg;
    cfg.port = 0;
    cfg.serviceName = "test-svc";
    HealthServer server(cfg, metrics_);

    auto result = server.start();
    ASSERT_TRUE(result.is_ok()) << result.error().message;
    const uint16_t boundPort = server.port();
    ASSERT_NE(boundPort, 0u);

    auto resp = httpGetResponse(boundPort, "/healthz");
    const auto body = resp.body_string();
    EXPECT_EQ(resp.status_code, 200);
    EXPECT_TRUE(body.find("\"status\":\"healthy\"") != std::string::npos);
    EXPECT_TRUE(body.find("\"service\":\"test-svc\"") != std::string::npos);
    EXPECT_TRUE(body.find("\"uptime_seconds\":") != std::string::npos);

    server.stop();
}

TEST_F(HealthServerTest, ReadyzEndpointNotReady) {
    HealthServerConfig cfg;
    cfg.port = 0;
    cfg.serviceName = "test-svc";
    HealthServer server(cfg, metrics_);

    auto result = server.start();
    ASSERT_TRUE(result.is_ok()) << result.error().message;
    const uint16_t boundPort = server.port();

    auto resp = httpGetResponse(boundPort, "/readyz");
    const auto body = resp.body_string();
    EXPECT_EQ(resp.status_code, 503);
    EXPECT_TRUE(body.find("not_ready") != std::string::npos);

    server.stop();
}

TEST_F(HealthServerTest, ReadyzEndpointReady) {
    HealthServerConfig cfg;
    cfg.port = 0;
    cfg.serviceName = "test-svc";
    HealthServer server(cfg, metrics_);

    auto result = server.start();
    ASSERT_TRUE(result.is_ok()) << result.error().message;
    const uint16_t boundPort = server.port();

    server.setReady(true);

    auto resp = httpGetResponse(boundPort, "/readyz");
    const auto body = resp.body_string();
    EXPECT_EQ(resp.status_code, 200);
    EXPECT_TRUE(body.find("\"status\":\"healthy\"") != std::string::npos);

    server.stop();
}

TEST_F(HealthServerTest, MetricsEndpoint) {
    HealthServerConfig cfg;
    cfg.port = 0;
    cfg.serviceName = "test-svc";
    HealthServer server(cfg, metrics_);

    metrics_.incrementCounter("test_requests_total", 42);
    metrics_.setGauge("test_ccu", 100.0);

    auto result = server.start();
    ASSERT_TRUE(result.is_ok()) << result.error().message;
    const uint16_t boundPort = server.port();

    auto resp = httpGetResponse(boundPort, "/metrics");
    const auto body = resp.body_string();
    const auto contentType = resp.get_header("Content-Type");
    EXPECT_EQ(resp.status_code, 200);
    ASSERT_TRUE(contentType.has_value());
    EXPECT_TRUE(contentType->find("text/plain") != std::string::npos);
    EXPECT_TRUE(body.find("test_requests_total 42") != std::string::npos);
    EXPECT_TRUE(body.find("test_ccu 100") != std::string::npos);

    server.stop();
}

TEST_F(HealthServerTest, UnknownPathReturns404) {
    HealthServerConfig cfg;
    cfg.port = 0;
    cfg.serviceName = "test-svc";
    HealthServer server(cfg, metrics_);

    auto result = server.start();
    ASSERT_TRUE(result.is_ok()) << result.error().message;
    const uint16_t boundPort = server.port();

    auto resp = httpGetResponse(boundPort, "/unknown");
    EXPECT_EQ(resp.status_code, 404);

    server.stop();
}

TEST_F(HealthServerTest, HealthzShowsDegradedComponents) {
    HealthServerConfig cfg;
    cfg.port = 0;
    cfg.serviceName = "test-svc";
    HealthServer server(cfg, metrics_);

    metrics_.setComponentHealth("database", HealthStatus::Healthy);
    metrics_.setComponentHealth("cache", HealthStatus::Degraded);

    auto result = server.start();
    ASSERT_TRUE(result.is_ok()) << result.error().message;
    const uint16_t boundPort = server.port();

    auto resp = httpGetResponse(boundPort, "/healthz");
    const auto body = resp.body_string();
    EXPECT_EQ(resp.status_code, 200);
    EXPECT_TRUE(body.find("\"status\":\"degraded\"") != std::string::npos);
    EXPECT_TRUE(body.find("\"database\":\"healthy\"") != std::string::npos);
    EXPECT_TRUE(body.find("\"cache\":\"degraded\"") != std::string::npos);

    server.stop();
}
