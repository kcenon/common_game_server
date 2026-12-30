/// @file dbproxy_grpc.cpp
/// @brief gRPC server and client implementation for cgs.dbproxy.v1.DBProxyService.

#include "cgs/service/dbproxy_grpc.hpp"

#include "cgs/foundation/error_code.hpp"
#include "cgs/service/dbproxy_server.hpp"

#include <variant>

namespace cgs::service {

namespace {

using cgs::foundation::DbNull;
using cgs::foundation::DbRow;
using cgs::foundation::DbValue;
using cgs::foundation::ErrorCode;
using cgs::foundation::GameResult;
using cgs::foundation::makeError;
using cgs::foundation::QueryResult;

constexpr const char* kMethodQuery = "/cgs.dbproxy.v1.DBProxyService/Query";
constexpr const char* kMethodExecute = "/cgs.dbproxy.v1.DBProxyService/Execute";
constexpr const char* kMethodInvalidateCache = "/cgs.dbproxy.v1.DBProxyService/InvalidateCache";
constexpr const char* kMethodGetPoolStats = "/cgs.dbproxy.v1.DBProxyService/GetPoolStats";

constexpr uint32_t kValNull = 0;
constexpr uint32_t kValString = 1;
constexpr uint32_t kValInt64 = 2;
constexpr uint32_t kValDouble = 3;
constexpr uint32_t kValBool = 4;

kcenon::container::value_container encodeQueryResult(const QueryResult& rows) {
    kcenon::container::value_container vc;
    rpc_codec::setU32(vc, "row_count", static_cast<uint32_t>(rows.size()));
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto rp = "r." + std::to_string(i) + ".";
        rpc_codec::setU32(vc, rp + "ccnt", static_cast<uint32_t>(rows[i].size()));
        std::size_t j = 0;
        for (const auto& [colName, val] : rows[i]) {
            const auto cp = rp + "c." + std::to_string(j) + ".";
            rpc_codec::setString(vc, cp + "k", colName);
            std::visit(
                [&](const auto& v) {
                    using T = std::decay_t<decltype(v)>;
                    if constexpr (std::is_same_v<T, DbNull>) {
                        rpc_codec::setU32(vc, cp + "t", kValNull);
                    } else if constexpr (std::is_same_v<T, std::string>) {
                        rpc_codec::setU32(vc, cp + "t", kValString);
                        rpc_codec::setString(vc, cp + "v", v);
                    } else if constexpr (std::is_same_v<T, std::int64_t>) {
                        rpc_codec::setU32(vc, cp + "t", kValInt64);
                        rpc_codec::setI64(vc, cp + "v", v);
                    } else if constexpr (std::is_same_v<T, double>) {
                        rpc_codec::setU32(vc, cp + "t", kValDouble);
                        rpc_codec::setDouble(vc, cp + "v", v);
                    } else if constexpr (std::is_same_v<T, bool>) {
                        rpc_codec::setU32(vc, cp + "t", kValBool);
                        rpc_codec::setBool(vc, cp + "v", v);
                    }
                },
                val);
            ++j;
        }
    }
    return vc;
}

QueryResult decodeQueryResult(const kcenon::container::value_container& vc) {
    const auto rowCount = rpc_codec::getU32(vc, "row_count");
    QueryResult rows;
    rows.reserve(rowCount);
    for (uint32_t i = 0; i < rowCount; ++i) {
        const auto rp = "r." + std::to_string(i) + ".";
        const auto colCount = rpc_codec::getU32(vc, rp + "ccnt");
        DbRow row;
        for (uint32_t j = 0; j < colCount; ++j) {
            const auto cp = rp + "c." + std::to_string(j) + ".";
            const auto key = rpc_codec::getString(vc, cp + "k");
            const auto tag = rpc_codec::getU32(vc, cp + "t", kValNull);
            switch (tag) {
                case kValString:
                    row.emplace(key, DbValue{rpc_codec::getString(vc, cp + "v")});
                    break;
                case kValInt64:
                    row.emplace(key, DbValue{rpc_codec::getI64(vc, cp + "v")});
                    break;
                case kValDouble:
                    row.emplace(key, DbValue{rpc_codec::getDouble(vc, cp + "v")});
                    break;
                case kValBool:
                    row.emplace(key, DbValue{rpc_codec::getBool(vc, cp + "v")});
                    break;
                case kValNull:
                default:
                    row.emplace(key, DbValue{DbNull{}});
                    break;
            }
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

}  // namespace

// ── DBProxyGrpcServer ───────────────────────────────────────────────────────

DBProxyGrpcServer::DBProxyGrpcServer(std::shared_ptr<DBProxyServer> dbproxyServer,
                                     ServiceRpcServerConfig rpcConfig)
    : dbproxyServer_(std::move(dbproxyServer)), rpcServer_([&] {
          if (rpcConfig.serviceName.empty() || rpcConfig.serviceName == "cgs.service") {
              rpcConfig.serviceName = std::string(kServiceName);
          }
          return std::move(rpcConfig);
      }()) {
    rpcServer_.registerUnary(
        kMethodQuery,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!dbproxyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "dbproxy server unavailable"));
            }
            const auto sql = rpc_codec::getString(req, "sql");
            auto res = dbproxyServer_->query(sql);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            return GameResult<kcenon::container::value_container>::ok(
                encodeQueryResult(res.value()));
        });

    rpcServer_.registerUnary(
        kMethodExecute,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!dbproxyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "dbproxy server unavailable"));
            }
            const auto sql = rpc_codec::getString(req, "sql");
            auto res = dbproxyServer_->execute(sql);
            if (res.is_err()) {
                return GameResult<kcenon::container::value_container>::err(res.error());
            }
            kcenon::container::value_container resp;
            rpc_codec::setU64(resp, "affected_rows", res.value());
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    rpcServer_.registerUnary(
        kMethodInvalidateCache,
        [this](const RpcCallContext&, const kcenon::container::value_container& req)
            -> GameResult<kcenon::container::value_container> {
            if (!dbproxyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "dbproxy server unavailable"));
            }
            const auto tableName = rpc_codec::getString(req, "table_name");
            const auto count = dbproxyServer_->invalidateCache(tableName);
            kcenon::container::value_container resp;
            rpc_codec::setU64(resp, "invalidated_count", static_cast<uint64_t>(count));
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });

    rpcServer_.registerUnary(
        kMethodGetPoolStats,
        [this](const RpcCallContext&, const kcenon::container::value_container&)
            -> GameResult<kcenon::container::value_container> {
            if (!dbproxyServer_) {
                return GameResult<kcenon::container::value_container>::err(
                    makeError(ErrorCode::RpcUnavailable, "dbproxy server unavailable"));
            }
            const auto st = dbproxyServer_->poolStats();
            kcenon::container::value_container resp;
            rpc_codec::setU64(resp, "primary_active", static_cast<uint64_t>(st.primaryActive));
            rpc_codec::setU64(resp, "primary_total", static_cast<uint64_t>(st.primaryTotal));
            rpc_codec::setU64(resp, "replica_active", static_cast<uint64_t>(st.replicaActive));
            rpc_codec::setU64(resp, "replica_total", static_cast<uint64_t>(st.replicaTotal));
            rpc_codec::setU64(resp, "replica_count", static_cast<uint64_t>(st.replicaCount));
            rpc_codec::setU64(resp, "cache_entries", static_cast<uint64_t>(st.cacheEntries));
            rpc_codec::setDouble(resp, "cache_hit_rate", st.cacheHitRate);
            return GameResult<kcenon::container::value_container>::ok(std::move(resp));
        });
}

DBProxyGrpcServer::~DBProxyGrpcServer() {
    stop();
}

GameResult<void> DBProxyGrpcServer::start() {
    return rpcServer_.start();
}

void DBProxyGrpcServer::stop() {
    rpcServer_.stop();
}

bool DBProxyGrpcServer::isRunning() const noexcept {
    return rpcServer_.isRunning();
}

uint16_t DBProxyGrpcServer::boundPort() const noexcept {
    return rpcServer_.boundPort();
}

const std::string& DBProxyGrpcServer::activeCertPath() const noexcept {
    return rpcServer_.activeCertPath();
}

void DBProxyGrpcServer::setServing(bool serving) {
    rpcServer_.setServing(serving);
}

uint64_t DBProxyGrpcServer::requestCount() const noexcept {
    return rpcServer_.requestCount();
}

uint64_t DBProxyGrpcServer::tracedRequestCount() const noexcept {
    return rpcServer_.tracedRequestCount();
}

// ── DBProxyGrpcClient ───────────────────────────────────────────────────────

DBProxyGrpcClient::DBProxyGrpcClient(ServiceRpcClientConfig rpcConfig)
    : rpcClient_([&] {
          rpcConfig.enableGzipCompression = true;
          return std::move(rpcConfig);
      }()) {}

DBProxyGrpcClient::~DBProxyGrpcClient() {
    disconnect();
}

GameResult<void> DBProxyGrpcClient::connect() {
    return rpcClient_.connect();
}

void DBProxyGrpcClient::disconnect() {
    rpcClient_.disconnect();
}

bool DBProxyGrpcClient::isConnected() const noexcept {
    return rpcClient_.isConnected();
}

GameResult<bool> DBProxyGrpcClient::checkHealth() const {
    return rpcClient_.checkHealth(DBProxyGrpcServer::kServiceName);
}

std::size_t DBProxyGrpcClient::refreshEndpointHealth() {
    return rpcClient_.refreshEndpointHealth(DBProxyGrpcServer::kServiceName);
}

RpcCircuitState DBProxyGrpcClient::circuitState() const noexcept {
    return rpcClient_.circuitState();
}

GameResult<QueryResult> DBProxyGrpcClient::query(std::string_view sql) {
    kcenon::container::value_container req;
    rpc_codec::setString(req, "sql", std::string(sql));

    auto res = rpcClient_.callUnary(kMethodQuery, req);
    if (res.is_err()) {
        return GameResult<QueryResult>::err(res.error());
    }
    return GameResult<QueryResult>::ok(decodeQueryResult(res.value()));
}

GameResult<uint64_t> DBProxyGrpcClient::execute(std::string_view sql) {
    kcenon::container::value_container req;
    rpc_codec::setString(req, "sql", std::string(sql));

    auto res = rpcClient_.callUnary(kMethodExecute, req);
    if (res.is_err()) {
        return GameResult<uint64_t>::err(res.error());
    }
    return GameResult<uint64_t>::ok(rpc_codec::getU64(res.value(), "affected_rows"));
}

GameResult<std::size_t> DBProxyGrpcClient::invalidateCache(std::string_view tableName) {
    kcenon::container::value_container req;
    rpc_codec::setString(req, "table_name", std::string(tableName));

    auto res = rpcClient_.callUnary(kMethodInvalidateCache, req);
    if (res.is_err()) {
        return GameResult<std::size_t>::err(res.error());
    }
    return GameResult<std::size_t>::ok(
        static_cast<std::size_t>(rpc_codec::getU64(res.value(), "invalidated_count")));
}

GameResult<PoolStats> DBProxyGrpcClient::getPoolStats() {
    kcenon::container::value_container req;
    auto res = rpcClient_.callUnary(kMethodGetPoolStats, req);
    if (res.is_err()) {
        return GameResult<PoolStats>::err(res.error());
    }

    const auto& vc = res.value();
    PoolStats st;
    st.primaryActive = static_cast<std::size_t>(rpc_codec::getU64(vc, "primary_active"));
    st.primaryTotal = static_cast<std::size_t>(rpc_codec::getU64(vc, "primary_total"));
    st.replicaActive = static_cast<std::size_t>(rpc_codec::getU64(vc, "replica_active"));
    st.replicaTotal = static_cast<std::size_t>(rpc_codec::getU64(vc, "replica_total"));
    st.replicaCount = static_cast<std::size_t>(rpc_codec::getU64(vc, "replica_count"));
    st.cacheEntries = static_cast<std::size_t>(rpc_codec::getU64(vc, "cache_entries"));
    st.cacheHitRate = rpc_codec::getDouble(vc, "cache_hit_rate");
    return GameResult<PoolStats>::ok(st);
}

}  // namespace cgs::service
