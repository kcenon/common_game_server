/// @file game_metrics.cpp
/// @brief GameMetrics implementation backed by kcenon::monitoring 2.0.0.
///
/// NOTE: Do NOT include <kcenon/monitoring/tracing/trace_context.h> alongside
/// <kcenon/monitoring/tracing/distributed_tracer.h>; distributed_tracer.h
/// already defines kcenon::monitoring::trace_context with W3C helpers.

#include "cgs/foundation/game_metrics.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <kcenon/monitoring/core/performance_monitor.h>
#include <kcenon/monitoring/exporters/metric_exporters.h>
#include <kcenon/monitoring/exporters/trace_exporters.h>
#include <kcenon/monitoring/health/health_monitor.h>
#include <kcenon/monitoring/tracing/distributed_tracer.h>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace cgs::foundation {

// ── HistogramBuckets factory methods ────────────────────────────────────────

HistogramBuckets HistogramBuckets::defaultLatency() {
    return HistogramBuckets{{1, 5, 10, 25, 50, 100, 250, 500, 1000}};
}

HistogramBuckets HistogramBuckets::defaultDuration() {
    return HistogramBuckets{{0.1, 0.5, 1, 2.5, 5, 10, 25, 50}};
}

namespace {

struct HistogramData {
    std::vector<double> boundaries;
    std::vector<uint64_t> bucketCounts;
    uint64_t totalCount{0};
    double totalSum{0.0};

    explicit HistogramData(std::vector<double> bounds)
        : boundaries(std::move(bounds)), bucketCounts(boundaries.size() + 1, 0) {}

    void record(double value) {
        for (std::size_t i = 0; i < boundaries.size(); ++i) {
            if (value <= boundaries[i]) {
                ++bucketCounts[i];
            }
        }
        ++bucketCounts.back();
        ++totalCount;
        totalSum += value;
    }
};

std::string formatDouble(double value) {
    if (std::isinf(value)) {
        return value > 0 ? "+Inf" : "-Inf";
    }
    if (std::isnan(value)) {
        return "NaN";
    }
    std::ostringstream oss;
    oss << value;
    return oss.str();
}

std::string generateHexId(std::size_t hexLen) {
    thread_local std::mt19937_64 gen(std::random_device{}());
    std::uniform_int_distribution<uint64_t> dist;
    std::string out;
    out.reserve(hexLen);
    while (out.size() < hexLen) {
        char buf[17];
        std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(dist(gen)));
        out.append(buf, std::min<std::size_t>(16, hexLen - out.size()));
    }
    return out;
}

std::string normalizeHexId(const std::string& raw, std::size_t targetLen) {
    std::string hex;
    hex.reserve(targetLen);
    for (char c : raw) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) {
            hex.push_back(c);
        } else if (c >= 'A' && c <= 'F') {
            hex.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (hex.size() == targetLen) {
            break;
        }
    }
    if (hex.size() < targetLen) {
        hex.append(generateHexId(targetLen - hex.size()));
    }
    return hex;
}

kcenon::monitoring::health_check_result toMonitoringHealth(HealthStatus status) {
    switch (status) {
        case HealthStatus::Healthy:
            return kcenon::monitoring::health_check_result::healthy("healthy");
        case HealthStatus::Degraded:
            return kcenon::monitoring::health_check_result::degraded("degraded");
        case HealthStatus::Unhealthy:
            return kcenon::monitoring::health_check_result::unhealthy("unhealthy");
    }
    return kcenon::monitoring::health_check_result::unhealthy("unknown");
}

HealthStatus fromMonitoringHealth(kcenon::monitoring::health_status status) noexcept {
    switch (status) {
        case kcenon::monitoring::health_status::healthy:
            return HealthStatus::Healthy;
        case kcenon::monitoring::health_status::degraded:
            return HealthStatus::Degraded;
        case kcenon::monitoring::health_status::unhealthy:
        case kcenon::monitoring::health_status::unknown:
            return HealthStatus::Unhealthy;
    }
    return HealthStatus::Unhealthy;
}

bool isForbiddenHighCardinalityTag(std::string_view key) noexcept {
    static const std::unordered_set<std::string_view> kForbidden = {
        "player_id",
        "playerId",
        "session_id",
        "sessionId",
        "entity_id",
        "entityId",
        "user_id",
        "userId",
        "trace_id",
        "traceId",
        "span_id",
        "spanId",
    };
    return kForbidden.count(key) > 0;
}

}  // namespace

// ── Impl ────────────────────────────────────────────────────────────────────

struct GameMetrics::Impl {
    kcenon::monitoring::performance_monitor perfMonitor{"cgs_metrics"};
    kcenon::monitoring::distributed_tracer tracer;
    mutable kcenon::monitoring::health_monitor healthMonitor;

    // Fast lookup mirrors for typed values and Prometheus bucket exposition.
    mutable std::mutex metricsMutex;
    std::unordered_map<std::string, uint64_t> counters;
    std::unordered_map<std::string, double> gauges;
    std::unordered_map<std::string, HistogramData> histograms;
    std::unordered_map<std::string, MetricTags> counterTags;
    std::unordered_map<std::string, MetricTags> gaugeTags;

    // Active tracing spans keyed by local numeric span ID.
    mutable std::mutex traceMutex;
    std::atomic<uint64_t> nextSpanId{1};
    std::unordered_map<uint64_t, std::shared_ptr<kcenon::monitoring::trace_span>> activeSpans;

    // Component health state backed by kcenon::monitoring::health_monitor.
    mutable std::mutex healthMutex;
    std::string serviceName{"cgs"};
    std::unordered_map<std::string, std::shared_ptr<std::atomic<HealthStatus>>> componentStates;

    bool withinSeriesCapLocked(const std::string& key) const {
        const std::size_t totalSeries = counters.size() + gauges.size() + histograms.size();
        if (totalSeries < kMaxMetricSeries) {
            return true;
        }
        return counters.count(key) > 0 || gauges.count(key) > 0 || histograms.count(key) > 0;
    }
};

// ── Construction / destruction / move ───────────────────────────────────────

GameMetrics::GameMetrics() : impl_(std::make_unique<Impl>()) {}

GameMetrics::~GameMetrics() = default;

GameMetrics::GameMetrics(GameMetrics&&) noexcept = default;
GameMetrics& GameMetrics::operator=(GameMetrics&&) noexcept = default;

// ── Tag sanitization ────────────────────────────────────────────────────────

MetricTags GameMetrics::sanitizeTags(const MetricTags& tags) {
    MetricTags clean;
    for (const auto& [k, v] : tags) {
        if (!k.empty() && !isForbiddenHighCardinalityTag(k)) {
            clean.emplace(k, v);
        }
    }
    return clean;
}

// ── Counters ────────────────────────────────────────────────────────────────

void GameMetrics::incrementCounter(std::string_view name, uint64_t value) {
    incrementCounter(name, value, {});
}

void GameMetrics::incrementCounter(std::string_view name, uint64_t value, const MetricTags& tags) {
    auto key = std::string(name);
    auto cleanTags = sanitizeTags(tags);

    {
        std::lock_guard lock(impl_->metricsMutex);
        if (!impl_->withinSeriesCapLocked(key)) {
            return;
        }
        impl_->counters[key] += value;
        if (!cleanTags.empty()) {
            impl_->counterTags[key] = cleanTags;
        }
    }

    (void)impl_->perfMonitor.record_counter(key, static_cast<double>(value), cleanTags);
}

uint64_t GameMetrics::counterValue(std::string_view name) const {
    std::lock_guard lock(impl_->metricsMutex);
    auto it = impl_->counters.find(std::string(name));
    return (it != impl_->counters.end()) ? it->second : 0u;
}

// ── Gauges ──────────────────────────────────────────────────────────────────

void GameMetrics::setGauge(std::string_view name, double value) {
    setGauge(name, value, {});
}

void GameMetrics::setGauge(std::string_view name, double value, const MetricTags& tags) {
    auto key = std::string(name);
    auto cleanTags = sanitizeTags(tags);

    {
        std::lock_guard lock(impl_->metricsMutex);
        if (!impl_->withinSeriesCapLocked(key)) {
            return;
        }
        impl_->gauges[key] = value;
        if (!cleanTags.empty()) {
            impl_->gaugeTags[key] = cleanTags;
        }
    }

    (void)impl_->perfMonitor.record_gauge(key, value, cleanTags);
}

void GameMetrics::incrementGauge(std::string_view name, double delta) {
    auto key = std::string(name);
    double updated = 0.0;
    {
        std::lock_guard lock(impl_->metricsMutex);
        if (!impl_->withinSeriesCapLocked(key)) {
            return;
        }
        updated = (impl_->gauges[key] += delta);
    }
    (void)impl_->perfMonitor.record_gauge(key, updated);
}

void GameMetrics::decrementGauge(std::string_view name, double delta) {
    incrementGauge(name, -delta);
}

double GameMetrics::gaugeValue(std::string_view name) const {
    std::lock_guard lock(impl_->metricsMutex);
    auto it = impl_->gauges.find(std::string(name));
    return (it != impl_->gauges.end()) ? it->second : 0.0;
}

// ── Histograms ──────────────────────────────────────────────────────────────

void GameMetrics::registerHistogram(std::string_view name, HistogramBuckets buckets) {
    std::lock_guard lock(impl_->metricsMutex);
    auto key = std::string(name);
    if (!impl_->withinSeriesCapLocked(key)) {
        return;
    }
    if (impl_->histograms.find(key) == impl_->histograms.end()) {
        impl_->histograms.emplace(std::move(key), HistogramData(std::move(buckets.boundaries)));
    }
}

void GameMetrics::recordHistogram(std::string_view name, double value) {
    recordHistogram(name, value, {});
}

void GameMetrics::recordHistogram(std::string_view name, double value, const MetricTags& tags) {
    auto key = std::string(name);
    auto cleanTags = sanitizeTags(tags);

    bool recorded = false;
    {
        std::lock_guard lock(impl_->metricsMutex);
        auto it = impl_->histograms.find(key);
        if (it != impl_->histograms.end()) {
            it->second.record(value);
            recorded = true;
        }
    }

    if (recorded) {
        (void)impl_->perfMonitor.record_histogram(key, value, cleanTags);
    }
}

// ── Tracing (M10 Distributed Tracing) ───────────────────────────────────────

TraceSpan GameMetrics::startSpan(std::string_view name) {
    TraceSpan out;
    out.id = impl_->nextSpanId.fetch_add(1, std::memory_order_relaxed);
    out.name = std::string(name);
    out.startTime = std::chrono::steady_clock::now();
    out.ended = false;

    auto spanRes = impl_->tracer.start_span(out.name, impl_->serviceName);
    if (spanRes.is_ok() && spanRes.value()) {
        auto nativeSpan = spanRes.value();
        nativeSpan->trace_id = normalizeHexId(nativeSpan->trace_id, 32);
        nativeSpan->span_id = normalizeHexId(nativeSpan->span_id, 16);
        out.traceId = nativeSpan->trace_id;
        out.spanId = nativeSpan->span_id;
        out.parentSpanId = nativeSpan->parent_span_id;

        std::lock_guard lock(impl_->traceMutex);
        impl_->activeSpans[out.id] = std::move(nativeSpan);
    } else {
        out.traceId = generateHexId(32);
        out.spanId = generateHexId(16);
    }
    return out;
}

TraceSpan GameMetrics::startChildSpan(const TraceSpan& parent, std::string_view name) {
    TraceSpan out;
    out.id = impl_->nextSpanId.fetch_add(1, std::memory_order_relaxed);
    out.name = std::string(name);
    out.startTime = std::chrono::steady_clock::now();
    out.ended = false;

    kcenon::monitoring::trace_span parentRef;
    parentRef.trace_id = normalizeHexId(parent.traceId, 32);
    parentRef.span_id = normalizeHexId(parent.spanId, 16);
    parentRef.service_name = impl_->serviceName;
    parentRef.operation_name = parent.name;

    auto spanRes = impl_->tracer.start_child_span(parentRef, out.name);
    if (spanRes.is_ok() && spanRes.value()) {
        auto nativeSpan = spanRes.value();
        nativeSpan->trace_id = parentRef.trace_id;
        nativeSpan->parent_span_id = parentRef.span_id;
        nativeSpan->span_id = normalizeHexId(nativeSpan->span_id, 16);
        out.traceId = nativeSpan->trace_id;
        out.spanId = nativeSpan->span_id;
        out.parentSpanId = nativeSpan->parent_span_id;

        std::lock_guard lock(impl_->traceMutex);
        impl_->activeSpans[out.id] = std::move(nativeSpan);
    } else {
        out.traceId = parentRef.trace_id;
        out.parentSpanId = parentRef.span_id;
        out.spanId = generateHexId(16);
    }
    return out;
}

TraceSpan GameMetrics::startSpanFromTraceparent(std::string_view traceparent,
                                                std::string_view name) {
    auto ctxRes = kcenon::monitoring::trace_context::from_w3c_traceparent(std::string(traceparent));
    if (ctxRes.is_err()) {
        return startSpan(name);
    }

    TraceSpan out;
    out.id = impl_->nextSpanId.fetch_add(1, std::memory_order_relaxed);
    out.name = std::string(name);
    out.startTime = std::chrono::steady_clock::now();
    out.ended = false;

    auto ctx = ctxRes.value();
    auto spanRes = impl_->tracer.start_span_from_context(ctx, out.name);
    if (spanRes.is_ok() && spanRes.value()) {
        auto nativeSpan = spanRes.value();
        nativeSpan->trace_id = normalizeHexId(ctx.trace_id, 32);
        nativeSpan->parent_span_id = normalizeHexId(ctx.span_id, 16);
        nativeSpan->span_id = normalizeHexId(nativeSpan->span_id, 16);
        out.traceId = nativeSpan->trace_id;
        out.parentSpanId = nativeSpan->parent_span_id;
        out.spanId = nativeSpan->span_id;

        std::lock_guard lock(impl_->traceMutex);
        impl_->activeSpans[out.id] = std::move(nativeSpan);
    } else {
        out.traceId = normalizeHexId(ctx.trace_id, 32);
        out.parentSpanId = normalizeHexId(ctx.span_id, 16);
        out.spanId = generateHexId(16);
    }
    return out;
}

void GameMetrics::endSpan(TraceSpan& span) {
    span.ended = true;

    std::shared_ptr<kcenon::monitoring::trace_span> nativeSpan;
    {
        std::lock_guard lock(impl_->traceMutex);
        auto it = impl_->activeSpans.find(span.id);
        if (it != impl_->activeSpans.end()) {
            nativeSpan = std::move(it->second);
            impl_->activeSpans.erase(it);
        }
    }

    if (nativeSpan) {
        nativeSpan->status = kcenon::monitoring::trace_span::status_code::ok;
        (void)impl_->tracer.finish_span(std::move(nativeSpan));
    }
}

void GameMetrics::configureTraceExporter(std::string_view endpoint, std::string_view serviceName) {
    if (endpoint.empty()) {
        return;
    }
    kcenon::monitoring::trace_export_config cfg;
    cfg.endpoint = std::string(endpoint);
    cfg.format = kcenon::monitoring::trace_export_format::zipkin_json;
    cfg.service_name = std::string(serviceName);

    if (cfg.validate().is_ok()) {
        auto exporter = std::make_shared<kcenon::monitoring::zipkin_exporter>(cfg);
        impl_->tracer.set_exporter(std::move(exporter));
    }
}

// ── Health ───────────────────────────────────────────────────────────────────

void GameMetrics::setComponentHealth(std::string_view component, HealthStatus status) {
    std::lock_guard lock(impl_->healthMutex);
    auto key = std::string(component);
    auto it = impl_->componentStates.find(key);
    if (it != impl_->componentStates.end()) {
        it->second->store(status, std::memory_order_release);
        return;
    }

    auto state = std::make_shared<std::atomic<HealthStatus>>(status);
    impl_->componentStates.emplace(key, state);

    auto check = kcenon::monitoring::health_check_builder()
                     .with_name(key)
                     .with_type(kcenon::monitoring::health_check_type::readiness)
                     .with_check([state]() {
                         return toMonitoringHealth(state->load(std::memory_order_acquire));
                     })
                     .build();
    (void)impl_->healthMonitor.register_check(key, std::move(check));
}

HealthCheckResult GameMetrics::healthCheck() const {
    std::lock_guard lock(impl_->healthMutex);

    HealthCheckResult result;
    result.serviceName = impl_->serviceName;
    result.timestamp = std::chrono::system_clock::now();
    result.status = HealthStatus::Healthy;

    auto checks = impl_->healthMonitor.check_all();
    for (const auto& [name, monResult] : checks) {
        auto cgsStatus = fromMonitoringHealth(monResult.status);
        result.components.emplace(name, cgsStatus);
        if (cgsStatus == HealthStatus::Unhealthy) {
            result.status = HealthStatus::Unhealthy;
        } else if (cgsStatus == HealthStatus::Degraded && result.status == HealthStatus::Healthy) {
            result.status = HealthStatus::Degraded;
        }
    }
    return result;
}

// ── Prometheus scrape ───────────────────────────────────────────────────────

std::string GameMetrics::scrape() const {
    std::ostringstream out;
    std::lock_guard lock(impl_->metricsMutex);

    for (const auto& [name, value] : impl_->counters) {
        kcenon::monitoring::prometheus_metric_data prom;
        prom.name = name;
        prom.type = kcenon::monitoring::metric_type::counter;
        prom.value = static_cast<double>(value);
        if (auto tagIt = impl_->counterTags.find(name); tagIt != impl_->counterTags.end()) {
            prom.labels = tagIt->second;
        }
        out << prom.to_prometheus_text();
    }

    for (const auto& [name, value] : impl_->gauges) {
        kcenon::monitoring::prometheus_metric_data prom;
        prom.name = name;
        prom.type = kcenon::monitoring::metric_type::gauge;
        prom.value = value;
        if (auto tagIt = impl_->gaugeTags.find(name); tagIt != impl_->gaugeTags.end()) {
            prom.labels = tagIt->second;
        }
        out << prom.to_prometheus_text();
    }

    for (const auto& [name, data] : impl_->histograms) {
        out << "# TYPE " << name << " histogram\n";
        for (std::size_t i = 0; i < data.boundaries.size(); ++i) {
            out << name << "_bucket{le=\"" << formatDouble(data.boundaries[i]) << "\"} "
                << data.bucketCounts[i] << "\n";
        }
        out << name << "_bucket{le=\"+Inf\"} " << data.bucketCounts.back() << "\n";
        out << name << "_sum " << formatDouble(data.totalSum) << "\n";
        out << name << "_count " << data.totalCount << "\n";
    }

    return out.str();
}

// ── Reset ───────────────────────────────────────────────────────────────────

void GameMetrics::reset() {
    {
        std::lock_guard lock(impl_->metricsMutex);
        impl_->counters.clear();
        impl_->gauges.clear();
        impl_->histograms.clear();
        impl_->counterTags.clear();
        impl_->gaugeTags.clear();
    }
    impl_->perfMonitor.reset();
    {
        std::lock_guard lock(impl_->traceMutex);
        impl_->activeSpans.clear();
    }
    {
        std::lock_guard lock(impl_->healthMutex);
        for (const auto& [name, _] : impl_->componentStates) {
            (void)impl_->healthMonitor.unregister_check(name);
        }
        impl_->componentStates.clear();
    }
}

// ── Singleton ───────────────────────────────────────────────────────────────

GameMetrics& GameMetrics::instance() {
    static GameMetrics inst;
    return inst;
}

}  // namespace cgs::foundation
