#pragma once

/// @file game_metrics.hpp
/// @brief GameMetrics backed by kcenon::monitoring 2.0.0: performance_monitor,
///        Prometheus export, health_monitor, bounded label cardinality, and
///        M10 W3C distributed tracing.

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cgs::foundation {

// ── Metric types ────────────────────────────────────────────────────────────

/// Low-cardinality metric labels (high-cardinality IDs like player_id/session_id
/// are automatically stripped to protect monitoring_system cardinality limits).
using MetricTags = std::unordered_map<std::string, std::string>;

/// Classification of a metric for Prometheus TYPE annotation.
enum class MetricType : uint8_t { Counter, Gauge, Histogram };

/// Bucket boundaries for histogram metrics.
struct HistogramBuckets {
    /// Default latency buckets in milliseconds: {1,5,10,25,50,100,250,500,1000}.
    static HistogramBuckets defaultLatency();

    /// Default duration buckets in seconds: {0.1,0.5,1,2.5,5,10,25,50}.
    static HistogramBuckets defaultDuration();

    std::vector<double> boundaries;
};

// ── Tracing (M10 Distributed Tracing) ───────────────────────────────────────

/// Distributed trace span carrying W3C Trace Context identifiers backed by
/// kcenon::monitoring::distributed_tracer.
struct TraceSpan {
    uint64_t id{0};
    std::string traceId;
    std::string spanId;
    std::string parentSpanId;
    std::string name;
    std::chrono::steady_clock::time_point startTime{};
    bool ended{false};

    /// Format W3C traceparent header ("00-<32hex traceId>-<16hex spanId>-01").
    [[nodiscard]] std::string traceparent() const {
        if (traceId.size() != 32 || spanId.size() != 16) {
            return {};
        }
        return "00-" + traceId + "-" + spanId + "-01";
    }
};

// ── Health checking ─────────────────────────────────────────────────────────

/// Overall health status of a component or the service itself.
enum class HealthStatus : uint8_t { Healthy, Degraded, Unhealthy };

/// Aggregated health check result for the service.
struct HealthCheckResult {
    HealthStatus status{HealthStatus::Healthy};
    std::string serviceName;
    std::unordered_map<std::string, HealthStatus> components;
    std::chrono::system_clock::time_point timestamp{};
};

// ── GameMetrics ─────────────────────────────────────────────────────────────

/// Central metrics and distributed tracing facade backed by kcenon::monitoring 2.0.0.
class GameMetrics {
public:
    /// Hard upper bound on distinct metric series per metric store.
    static constexpr std::size_t kMaxMetricSeries = 1024;

    GameMetrics();
    ~GameMetrics();

    GameMetrics(const GameMetrics&) = delete;
    GameMetrics& operator=(const GameMetrics&) = delete;
    GameMetrics(GameMetrics&&) noexcept;
    GameMetrics& operator=(GameMetrics&&) noexcept;

    // ── Counters ────────────────────────────────────────────────────────

    /// Increment a counter by the given value (default 1).
    void incrementCounter(std::string_view name, uint64_t value = 1);

    /// Increment a tagged counter (high-cardinality tags are sanitized).
    void incrementCounter(std::string_view name, uint64_t value, const MetricTags& tags);

    /// Read the current counter value. Returns 0 if the counter does not exist.
    [[nodiscard]] uint64_t counterValue(std::string_view name) const;

    // ── Gauges ──────────────────────────────────────────────────────────

    /// Set a gauge to an absolute value.
    void setGauge(std::string_view name, double value);

    /// Set a tagged gauge (high-cardinality tags are sanitized).
    void setGauge(std::string_view name, double value, const MetricTags& tags);

    /// Increment a gauge by delta (default 1.0).
    void incrementGauge(std::string_view name, double delta = 1.0);

    /// Decrement a gauge by delta (default 1.0).
    void decrementGauge(std::string_view name, double delta = 1.0);

    /// Read the current gauge value. Returns 0.0 if the gauge does not exist.
    [[nodiscard]] double gaugeValue(std::string_view name) const;

    // ── Histograms ──────────────────────────────────────────────────────

    /// Register a histogram with the given bucket boundaries.
    void registerHistogram(std::string_view name, HistogramBuckets buckets);

    /// Record an observation in a previously registered histogram.
    void recordHistogram(std::string_view name, double value);

    /// Record a tagged observation in a previously registered histogram.
    void recordHistogram(std::string_view name, double value, const MetricTags& tags);

    // ── Tracing (M10) ───────────────────────────────────────────────────

    /// Begin a new root trace span via kcenon::monitoring::distributed_tracer.
    [[nodiscard]] TraceSpan startSpan(std::string_view name);

    /// Begin a child trace span linked to @p parent.
    [[nodiscard]] TraceSpan startChildSpan(const TraceSpan& parent, std::string_view name);

    /// Begin a span extracted from an incoming W3C `traceparent` header.
    [[nodiscard]] TraceSpan startSpanFromTraceparent(std::string_view traceparent,
                                                     std::string_view name);

    /// End a span and finish it in the underlying distributed_tracer.
    void endSpan(TraceSpan& span);

    /// Configure an external trace exporter endpoint (Zipkin/Jaeger/OTLP HTTP) on the tracer.
    void configureTraceExporter(std::string_view endpoint, std::string_view serviceName = "cgs");

    // ── Health ──────────────────────────────────────────────────────────

    /// Set the health status of a named component in kcenon::monitoring::health_monitor.
    void setComponentHealth(std::string_view component, HealthStatus status);

    /// Aggregate component statuses via kcenon::monitoring::health_monitor.
    [[nodiscard]] HealthCheckResult healthCheck() const;

    // ── Export ───────────────────────────────────────────────────────────

    /// Serialize all metrics in Prometheus text exposition format.
    [[nodiscard]] std::string scrape() const;

    // ── Utility ─────────────────────────────────────────────────────────

    /// Clear all metrics, histograms, spans, and health state.
    void reset();

    /// Sanitize tags by stripping forbidden high-cardinality labels.
    [[nodiscard]] static MetricTags sanitizeTags(const MetricTags& tags);

    // ── Singleton ───────────────────────────────────────────────────────

    /// Access the global GameMetrics instance.
    static GameMetrics& instance();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cgs::foundation
