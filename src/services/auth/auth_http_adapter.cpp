/// @file auth_http_adapter.cpp
/// @brief Optional public HTTP/HTTPS JSON Auth adapter backed by
///        kcenon::network::core::http_server.

#include "cgs/service/auth_http_adapter.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/foundation/game_metrics.hpp"
#include "cgs/service/auth_server.hpp"
#include "cgs/service/auth_types.hpp"
#include "cgs/service/json_util.hpp"

#include <kcenon/network/core/http_server.h>
#include <kcenon/network/transport_security.h>
#include <sstream>
#include <string>

namespace cgs::service {

namespace {

using cgs::foundation::ErrorCode;
using cgs::foundation::errorCode;
using cgs::foundation::GameMetrics;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;
using kcenon::network::http::http_request;
using kcenon::network::http::http_response;

http_response jsonResponse(int statusCode, std::string reason, std::string body) {
    http_response resp;
    resp.status_code = statusCode;
    resp.reason = std::move(reason);
    resp.set_header("Content-Type", "application/json");
    resp.set_body(body);
    return resp;
}

http_response jsonErrorResponse(int statusCode,
                                std::string reason,
                                const kcenon::common::error_info& err) {
    std::ostringstream oss;
    oss << R"({"ok":false,"code":)" << err.code << R"(,"error":")" << json::escape(err.message)
        << R"("})";
    return jsonResponse(statusCode, std::move(reason), oss.str());
}

std::string encodeTokenPairJson(const TokenPair& tp) {
    std::ostringstream oss;
    oss << R"({"ok":true,"access_token":")" << json::escape(tp.accessToken)
        << R"(","refresh_token":")" << json::escape(tp.refreshToken) << R"(","access_expires_in":)"
        << tp.accessExpiresIn.count() << R"(,"refresh_expires_in":)" << tp.refreshExpiresIn.count()
        << '}';
    return oss.str();
}

std::string extractClientIp(const http_request& req) {
    if (auto xff = req.get_header("X-Forwarded-For"); xff.has_value() && !xff->empty()) {
        if (auto comma = xff->find(','); comma != std::string::npos) {
            return xff->substr(0, comma);
        }
        return *xff;
    }
    if (auto xri = req.get_header("X-Real-IP"); xri.has_value() && !xri->empty()) {
        return *xri;
    }
    return "127.0.0.1";
}

}  // namespace

struct AuthHttpAdapter::Impl {
    std::shared_ptr<AuthServer> authServer;
    AuthHttpConfig config;
    std::unique_ptr<kcenon::network::core::http_server> server;

    Impl(std::shared_ptr<AuthServer> srv, AuthHttpConfig cfg)
        : authServer(std::move(srv)), config(std::move(cfg)) {}
};

AuthHttpAdapter::AuthHttpAdapter(std::shared_ptr<AuthServer> authServer, AuthHttpConfig config)
    : impl_(std::make_unique<Impl>(std::move(authServer), std::move(config))) {}

AuthHttpAdapter::~AuthHttpAdapter() {
    stop();
}

GameResult<void> AuthHttpAdapter::start() {
    if (!impl_->authServer) {
        return GameResult<void>::err(
            makeError(ErrorCode::InvalidArgument, "AuthHttpAdapter requires AuthServer"));
    }
    if (impl_->server && impl_->server->is_running()) {
        return GameResult<void>::ok(std::monostate{});
    }

    kcenon::network::core::http_server::config cfg;
    cfg.port = impl_->config.port;
    cfg.bind_address = impl_->config.bindAddress.empty() ? "0.0.0.0" : impl_->config.bindAddress;
    cfg.server_id = "cgs_auth_http";
    if (impl_->config.useTls && !impl_->config.certPath.empty() && !impl_->config.keyPath.empty()) {
        kcenon::network::tls_policy_config pol{};
        pol.cert_chain_path = impl_->config.certPath;
        pol.private_key_path = impl_->config.keyPath;
        if (!impl_->config.caPath.empty()) {
            pol.ca_bundle_path = impl_->config.caPath;
        }
        cfg.explicit_security = true;
        cfg.transport_sec = kcenon::network::transport_security::tls_strict(pol);
    }

    auto srv = std::make_unique<kcenon::network::core::http_server>(cfg);
    AuthServer* auth = impl_->authServer.get();

    srv->post("/auth/register", [auth](const http_request& req) {
        GameMetrics::instance().incrementCounter("cgs_auth_http_requests_total");
        auto fields = json::parseFlatObject(req.body_string());
        if (!fields.has_value()) {
            return jsonErrorResponse(
                400, "Bad Request", makeError(ErrorCode::InvalidJsonData, "invalid JSON body"));
        }
        UserCredentials creds;
        if (auto it = fields->find("username"); it != fields->end()) {
            creds.username = it->second;
        }
        if (auto it = fields->find("email"); it != fields->end()) {
            creds.email = it->second;
        }
        if (auto it = fields->find("password"); it != fields->end()) {
            creds.password = it->second;
        }
        auto res = auth->registerUser(creds);
        if (res.is_err()) {
            const auto ec = errorCode(res.error());
            const int status =
                (ec == ErrorCode::UserAlreadyExists || ec == ErrorCode::AlreadyExists) ? 409 : 400;
            return jsonErrorResponse(
                status, status == 409 ? "Conflict" : "Bad Request", res.error());
        }
        std::ostringstream oss;
        oss << R"({"ok":true,"user_id":)" << res.value().id << R"(,"username":")"
            << json::escape(res.value().username) << R"("})";
        return jsonResponse(201, "Created", oss.str());
    });

    srv->post("/auth/login", [auth](const http_request& req) {
        GameMetrics::instance().incrementCounter("cgs_auth_http_requests_total");
        auto fields = json::parseFlatObject(req.body_string());
        if (!fields.has_value()) {
            return jsonErrorResponse(
                400, "Bad Request", makeError(ErrorCode::InvalidJsonData, "invalid JSON body"));
        }
        std::string username;
        std::string password;
        if (auto it = fields->find("username"); it != fields->end()) {
            username = it->second;
        }
        if (auto it = fields->find("password"); it != fields->end()) {
            password = it->second;
        }
        auto res = auth->login(username, password, extractClientIp(req));
        if (res.is_err()) {
            const auto ec = errorCode(res.error());
            const int status = (ec == ErrorCode::RateLimitExceeded) ? 429 : 401;
            return jsonErrorResponse(
                status, status == 429 ? "Too Many Requests" : "Unauthorized", res.error());
        }
        return jsonResponse(200, "OK", encodeTokenPairJson(res.value()));
    });

    srv->post("/auth/refresh", [auth](const http_request& req) {
        GameMetrics::instance().incrementCounter("cgs_auth_http_requests_total");
        auto fields = json::parseFlatObject(req.body_string());
        if (!fields.has_value()) {
            return jsonErrorResponse(
                400, "Bad Request", makeError(ErrorCode::InvalidJsonData, "invalid JSON body"));
        }
        std::string refreshToken;
        if (auto it = fields->find("refresh_token"); it != fields->end()) {
            refreshToken = it->second;
        }
        auto res = auth->refreshToken(refreshToken);
        if (res.is_err()) {
            return jsonErrorResponse(401, "Unauthorized", res.error());
        }
        return jsonResponse(200, "OK", encodeTokenPairJson(res.value()));
    });

    srv->get("/auth/validate", [auth](const http_request& req) {
        GameMetrics::instance().incrementCounter("cgs_auth_http_requests_total");
        auto authHdr = req.get_header("Authorization");
        std::string_view token;
        if (authHdr.has_value()) {
            std::string_view hv(*authHdr);
            if (hv.size() > 7 && kcenon::network::http::iequals_ascii(hv.substr(0, 7), "Bearer ")) {
                token = hv.substr(7);
            }
        }
        if (token.empty()) {
            return jsonErrorResponse(
                401, "Unauthorized", makeError(ErrorCode::InvalidToken, "missing bearer token"));
        }
        auto res = auth->validateToken(token);
        if (res.is_err()) {
            return jsonErrorResponse(401, "Unauthorized", res.error());
        }
        std::ostringstream oss;
        oss << R"({"ok":true,"valid":true,"subject":")" << json::escape(res.value().subject)
            << R"(","username":")" << json::escape(res.value().username) << R"("})";
        return jsonResponse(200, "OK", oss.str());
    });

    srv->set_default_handler([](const http_request&) {
        return jsonResponse(404, "Not Found", R"({"ok":false,"error":"not found"})");
    });

    auto startRes = srv->start(impl_->config.port);
    if (startRes.is_err()) {
        return GameResult<void>::err(
            makeError(ErrorCode::ListenFailed,
                      "Failed to start auth HTTP adapter: " + startRes.error().message));
    }

    impl_->server = std::move(srv);
    return GameResult<void>::ok(std::monostate{});
}

void AuthHttpAdapter::stop() {
    if (!impl_->server) {
        return;
    }
    (void)impl_->server->stop();
    impl_->server->wait_for_stop();
    impl_->server.reset();
}

bool AuthHttpAdapter::isRunning() const noexcept {
    return impl_->server && impl_->server->is_running();
}

uint16_t AuthHttpAdapter::boundPort() const noexcept {
    if (impl_->server && impl_->server->is_running()) {
        const auto bound = impl_->server->bound_port();
        if (bound != 0) {
            return bound;
        }
    }
    return impl_->config.port;
}

}  // namespace cgs::service
