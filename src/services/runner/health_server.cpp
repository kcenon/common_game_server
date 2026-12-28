/// @file health_server.cpp
/// @brief HTTP health/metrics server implementation backed by
///        kcenon::network::core::http_server.
///
/// Exposes GET /healthz, /readyz, and /metrics for K8s probes and Prometheus
/// scraping without raw OS socket management.

#include "cgs/service/health_server.hpp"

#include "cgs/foundation/game_metrics.hpp"
#include "cgs/foundation/game_result.hpp"

#include <atomic>
#include <chrono>
#include <kcenon/network/core/http_server.h>
#include <sstream>
#include <string>

namespace cgs::service {

namespace {

/// Format HealthCheckResult as JSON.
std::string healthToJson(const cgs::foundation::HealthCheckResult& result,
                         std::chrono::seconds uptime) {
    std::ostringstream out;
    out << R"({"status":")";

    switch (result.status) {
        case cgs::foundation::HealthStatus::Healthy:
            out << "healthy";
            break;
        case cgs::foundation::HealthStatus::Degraded:
            out << "degraded";
            break;
        case cgs::foundation::HealthStatus::Unhealthy:
            out << "unhealthy";
            break;
    }

    out << R"(","service":")" << result.serviceName << R"(","uptime_seconds":)" << uptime.count();

    if (!result.components.empty()) {
        out << R"(,"components":{)";
        bool first = true;
        for (const auto& [name, status] : result.components) {
            if (!first) {
                out << ",";
            }
            first = false;
            out << R"(")" << name << R"(":)";
            switch (status) {
                case cgs::foundation::HealthStatus::Healthy:
                    out << R"("healthy")";
                    break;
                case cgs::foundation::HealthStatus::Degraded:
                    out << R"("degraded")";
                    break;
                case cgs::foundation::HealthStatus::Unhealthy:
                    out << R"("unhealthy")";
                    break;
            }
        }
        out << "}";
    }

    out << "}";
    return out.str();
}

}  // anonymous namespace

// ── Impl ────────────────────────────────────────────────────────────────────

struct HealthServer::Impl {
    HealthServerConfig config;
    cgs::foundation::GameMetrics& metrics;
    std::atomic<bool> ready{false};
    std::chrono::steady_clock::time_point startTime{};
    std::unique_ptr<kcenon::network::core::http_server> server;

    Impl(HealthServerConfig cfg, cgs::foundation::GameMetrics& m)
        : config(std::move(cfg)), metrics(m) {}
};

// ── Public API ──────────────────────────────────────────────────────────────

HealthServer::HealthServer(HealthServerConfig config, cgs::foundation::GameMetrics& metrics)
    : impl_(std::make_unique<Impl>(std::move(config), metrics)) {}

HealthServer::~HealthServer() {
    stop();
}

cgs::foundation::GameResult<void> HealthServer::start() {
    if (impl_->server && impl_->server->is_running()) {
        return cgs::foundation::GameResult<void>::ok(std::monostate{});
    }

    kcenon::network::core::http_server::config serverCfg;
    serverCfg.port = impl_->config.port;
    serverCfg.bind_address = "0.0.0.0";
    serverCfg.server_id = "cgs_health_" + impl_->config.serviceName;

    auto srv = std::make_unique<kcenon::network::core::http_server>(serverCfg);
    Impl* self = impl_.get();

    srv->get("/healthz", [self](const kcenon::network::http::http_request&) {
        auto health = self->metrics.healthCheck();
        health.serviceName = self->config.serviceName;
        auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - self->startTime);
        return kcenon::network::http::http_response::ok(healthToJson(health, uptime),
                                                        "application/json");
    });

    srv->get("/readyz", [self](const kcenon::network::http::http_request&) {
        if (self->ready.load(std::memory_order_acquire)) {
            auto health = self->metrics.healthCheck();
            health.serviceName = self->config.serviceName;
            auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - self->startTime);
            return kcenon::network::http::http_response::ok(healthToJson(health, uptime),
                                                            "application/json");
        }

        kcenon::network::http::http_response resp;
        resp.status_code = 503;
        resp.reason = "Service Unavailable";
        resp.set_header("Content-Type", "application/json");
        resp.set_body(R"({"status":"not_ready","service":")" + self->config.serviceName + R"("})");
        return resp;
    });

    srv->get("/metrics", [self](const kcenon::network::http::http_request&) {
        return kcenon::network::http::http_response::ok(self->metrics.scrape(),
                                                        "text/plain; version=0.0.4; charset=utf-8");
    });

    srv->set_default_handler([](const kcenon::network::http::http_request&) {
        return kcenon::network::http::http_response::not_found("Not Found");
    });

    impl_->startTime = std::chrono::steady_clock::now();
    auto startRes = srv->start(impl_->config.port);
    if (startRes.is_err()) {
        return cgs::foundation::GameResult<void>::err(cgs::foundation::makeError(
            cgs::foundation::ErrorCode::ListenFailed,
            "Failed to start health HTTP server on port " + std::to_string(impl_->config.port) +
                ": " + startRes.error().message));
    }

    impl_->server = std::move(srv);
    return cgs::foundation::GameResult<void>::ok(std::monostate{});
}

void HealthServer::stop() {
    if (!impl_->server) {
        return;
    }

    (void)impl_->server->stop();
    impl_->server->wait_for_stop();
    impl_->server.reset();
}

void HealthServer::setReady(bool ready) {
    impl_->ready.store(ready, std::memory_order_release);
    impl_->metrics.setGauge("cgs_health_ready", ready ? 1.0 : 0.0);
}

bool HealthServer::isRunning() const {
    return impl_->server && impl_->server->is_running();
}

uint16_t HealthServer::port() const {
    if (impl_->server && impl_->server->is_running()) {
        const auto bound = impl_->server->bound_port();
        if (bound != 0) {
            return bound;
        }
    }
    return impl_->config.port;
}

}  // namespace cgs::service
