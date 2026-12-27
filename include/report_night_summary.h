#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>

#include "night_catalog.h"
#include "report_read_plan.h"
#include "report_records.h"
#include "report_sources.h"

namespace aircannect {

class LargeByteBuffer;

static constexpr uint8_t REPORT_NIGHT_METRIC_LEAK_MEAN_INDEX = 20;
static constexpr uint32_t REPORT_NIGHT_METRIC_LEAK_MEAN =
    1u << REPORT_NIGHT_METRIC_LEAK_MEAN_INDEX;
static constexpr uint32_t REPORT_NIGHT_METRIC_IPAP_MEAN = 1u << 21;
static constexpr uint32_t REPORT_NIGHT_METRIC_IPAP_50 = 1u << 22;
static constexpr uint32_t REPORT_NIGHT_METRIC_IPAP_95 = 1u << 23;
static_assert(static_cast<uint8_t>(NightCatalogMetric::Count) <=
                  REPORT_NIGHT_METRIC_LEAK_MEAN_INDEX,
              "catalog and derived report metrics must not overlap");

struct ReportNightMetrics {
    uint32_t valid_mask = 0;
    uint32_t str_mask = 0;
    uint32_t summary_mask = 0;
    int32_t leak_mean_milli = 0;
    int32_t ahi_milli = 0;
    int32_t obstructive_apnea_index_milli = 0;
    int32_t central_apnea_index_milli = 0;
    int32_t unknown_apnea_index_milli = 0;
    int32_t hypopnea_index_milli = 0;
    int32_t arousal_index_milli = 0;
    int32_t mask_pressure_50_milli = 0;
    int32_t leak_50_milli = 0;
    uint32_t duration_minutes = 0;
    int32_t mask_pressure_95_milli = 0;
    int32_t leak_95_milli = 0;
    int32_t minute_ventilation_50_milli = 0;
    int32_t minute_ventilation_95_milli = 0;
    int32_t respiratory_rate_50_milli = 0;
    int32_t respiratory_rate_95_milli = 0;
    int32_t tidal_volume_50_milli = 0;
    int32_t tidal_volume_95_milli = 0;
    int32_t spo2_median_milli = 0;
    uint32_t spo2_threshold_minutes = 0;
    uint32_t csr_minutes = 0;
    int32_t ipap_mean_milli = 0;
    int32_t ipap_50_milli = 0;
    int32_t ipap_95_milli = 0;
};

struct ReportEventCounts {
    uint32_t hypopnea = 0;
    uint32_t central_apnea = 0;
    uint32_t obstructive_apnea = 0;
    uint32_t unknown_apnea = 0;
    uint32_t arousal = 0;
    uint32_t csr = 0;
};

struct ReportMetricStatistics {
    bool valid = false;
    bool extrema_valid = false;
    int32_t min_milli = 0;
    int32_t max_milli = 0;
    int32_t mean_milli = 0;
    int32_t p50_milli = 0;
    int32_t p95_milli = 0;
};

struct ReportCalculatedMetrics {
    static constexpr size_t Count = 15;
    static constexpr int32_t LeakThresholdMilli = 24000;
    ReportMetricStatistics pressure;
    ReportMetricStatistics ipap;
    ReportMetricStatistics leak;
    ReportMetricStatistics minute_ventilation;
    ReportMetricStatistics respiratory_rate;
    ReportMetricStatistics tidal_volume;
    ReportMetricStatistics spo2;
    ReportMetricStatistics epap;
    ReportMetricStatistics flow_limitation;
    ReportMetricStatistics snore;
    ReportMetricStatistics inspiration_time;
    ReportMetricStatistics expiration_time;
    ReportMetricStatistics ie_ratio;
    ReportMetricStatistics target_ventilation;
    ReportMetricStatistics pulse;
    uint64_t leak_recorded_ms = 0;
    uint64_t leak_above_threshold_ms = 0;

    ReportMetricStatistics &at(size_t index);
    const ReportMetricStatistics &at(size_t index) const;
};

enum class ReportSnapshotStatus { Ready, Invalid, AllocationFailed, KeepPacked };

class ReportMetricAccumulator {
public:
    static constexpr size_t HistogramBins = 2048;

    class Channel {
    public:
        explicit Channel(ReportSignalId signal, bool expiration = false);
        bool tracked() const { return index_ >= 0; }
        uint16_t bin(int32_t value_milli) const;
    private:
        friend class ReportMetricAccumulator;
        int index_;
    };

    struct Histogram {
        // Stored window; count() addresses the full logical histogram.
        const uint32_t *bins = nullptr;
        size_t bin_count = 0;
        size_t first_bin = 0;
        int64_t sum_milli = 0;
        uint64_t samples = 0;
        int32_t minimum = 0;
        int32_t maximum = 0;
        bool extrema_valid = false;

        uint32_t count(size_t bin) const {
            return bin >= first_bin && bin - first_bin < bin_count
                ? bins[bin - first_bin] : 0;
        }
    };

    ReportMetricAccumulator();
    ~ReportMetricAccumulator();

    ReportMetricAccumulator(const ReportMetricAccumulator &) = delete;
    ReportMetricAccumulator &operator=(
        const ReportMetricAccumulator &) = delete;

    bool begin(uint32_t signal_mask);
    bool begin(const ReportReadPlan &plan,
               const uint8_t *checkpoint = nullptr, size_t checkpoint_size = 0);
    bool accept(ReportSignalId signal, int32_t value_milli,
                uint32_t duration_ms = 0);
    bool accept_expiration_time(int32_t value_milli);
    bool accept(Channel channel, uint16_t bin, int32_t value_milli,
                uint32_t duration_ms);
    ReportCalculatedMetrics finish() const;

    std::shared_ptr<const LargeByteBuffer> snapshot() const;
    // A closed contribution can be retained in packed form. Passing no
    // accumulator checks the snapshot without allocating dense histograms.
    static ReportSnapshotStatus read_snapshot(const uint8_t *data, size_t length,
        ReportMetricAccumulator *out = nullptr, uint32_t additional_signals = 0);
    bool restore(const uint8_t *data, size_t length,
                 uint32_t additional_signals = 0);
    bool merge(const ReportMetricAccumulator &other);

    // Pool complete session snapshots without unpacking a second set of bins.
    ReportSnapshotStatus merge_snapshot(const uint8_t *data, size_t length, size_t available_bytes);
    size_t bin_bytes() const;
    void retain_signals(uint32_t signal_mask);

    bool histogram(size_t index, Histogram &out) const;
    static ReportSignalId metric_signal(size_t index);
    static int32_t bin_value(size_t index, size_t bin);

    void clear();

private:
    static ReportSnapshotStatus decode_snapshot(const uint8_t *data, size_t length,
        ReportMetricAccumulator *out, uint32_t additional_signals, size_t *merge_budget);

    struct Runtime;
    Runtime *runtime_ = nullptr;
};

bool report_signal_has_metric_consumer(ReportSignalId signal);

void report_night_count_event(ReportEventCounts &counts,
                              const ReportEventRecord &event);
void report_night_metrics_from_catalog(const NightCatalogMetrics &source,
                                       ReportNightMetrics &target);
void report_night_complete_metrics(ReportNightMetrics &metrics,
                                   const ReportEventCounts &events,
                                   const ReportCalculatedMetrics &calculated,
                                   uint8_t requested_event_mask,
                                   uint8_t missing_event_mask,
                                   uint64_t csr_duration_ms);

}  // namespace aircannect
