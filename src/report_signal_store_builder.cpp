#include "report_signal_store_builder.h"

#include <algorithm>
#include <cmath>
#include <limits.h>
#include <new>
#include <numeric>
#include <optional>
#include <string.h>
#include <tuple>
#include <utility>
#include <vector>

#include "large_object.h"
#include "large_allocator.h"
#include "edf_bytes.h"
#include "edf_series.h"
#include "large_scratch_array.h"
#include "memory_manager.h"
#include "report_night_summary.h"
#include "report_session_statistics.h"
#include "report_build_checkpoint.h"
#include "report_night_histogram.h"
#include "report_planner.h"

#ifdef ARDUINO
#include "debug_log.h"
#endif

namespace aircannect {
namespace {

constexpr size_t INITIAL_EVENT_CAPACITY = 64;

// Keep the cutoff stable even if PLD arrives after BRP for the same minute.
constexpr uint32_t CAPTURE_SAMPLE_GRID_MS = std::lcm(
    std::lcm(AC_EDF_BRP_SAMPLE_MS, AC_EDF_PLD_SAMPLE_MS),
    std::lcm(AC_EDF_SA2_SAMPLE_MS, AC_EDF_TCV_SAMPLE_MS));

size_t block_buffer_budget() {
    return Memory::buffer_budget(2 * 1024 * 1024, 72 * 1024);
}

int64_t align_block_start(int64_t timestamp_ms) {
    int64_t remainder = timestamp_ms % REPORT_SIGNAL_STORE_BLOCK_MS;
    if (remainder < 0) remainder += REPORT_SIGNAL_STORE_BLOCK_MS;
    return timestamp_ms - remainder;
}

int64_t first_grid_sample(int64_t start_ms,
                          uint32_t interval_ms,
                          uint32_t phase_ms) {
    const uint32_t start_phase = report_grid_phase(start_ms, interval_ms);
    const uint32_t delta = phase_ms >= start_phase
        ? phase_ms - start_phase
        : interval_ms - (start_phase - phase_ms);
    return start_ms + delta;
}

uint64_t expected_samples(const NightCatalogTimeRange &session,
                          uint32_t interval_ms,
                          uint32_t phase_ms) {
    const int64_t first = first_grid_sample(
        session.start_ms, interval_ms, phase_ms);
    if (first >= session.end_ms) return 0;

    return 1 + static_cast<uint64_t>(
        (session.end_ms - 1 - first) / interval_ms);
}

uint8_t lod_mask(uint32_t interval_ms) {
    uint8_t mask = 0;
    if (interval_ms < 1000) mask |= REPORT_SIGNAL_STORE_LOD_1S;
    if (interval_ms < REPORT_SIGNAL_STORE_LOD_10S_MS) mask |= REPORT_SIGNAL_STORE_LOD_10S;
    return mask;
}

struct TrackWork {
    ReportSignalStoreTrack track;
    std::unique_ptr<ReportTrackPublication, void (*)(ReportTrackPublication *)> publication{
        nullptr, LargeObject::destroy<ReportTrackPublication>};
    ReportBuildTrackState closed;
    ReportBuildTrackState previous_full;
    ReportMetricAccumulator *tail_metrics = nullptr;
    bool source_present = false;
    std::shared_ptr<LargeByteBuffer> blocks[REPORT_SIGNAL_STORE_MAX_BLOCKS];
    std::shared_ptr<LargeByteBuffer> spare_block;
    uint8_t *sessions_seen = nullptr;
    uint8_t written_blocks[REPORT_SIGNAL_STORE_BLOCK_BITMAP_BYTES] = {};
    int newest_slot = -1;
    int append_slot = 0;
    int flushed_through = -1;
    NightCatalogTimeRange changed_samples;
    bool file_exists = false;
    bool recount_samples = false;
    int64_t last_accepted_ms = -1;
    size_t last_slot = 0;
    uint32_t next_sample_index = 0;

    bool direct_edf() const { return publication && publication->direct_edf; }

    bool ready_to_flush(size_t slot, bool include_partial, bool final_flush) const {
        // A direct EDF quarter can span records, files and sessions.
        const bool allow_tail = include_partial && (final_flush || !direct_edf());
        return blocks[slot] && (allow_tail || static_cast<int>(slot) < newest_slot);
    }

    const NightCatalogTimeRange *changes(size_t slot, bool append_only) const {
        // A direct EDF block is written once. A later, unpublished block
        // may reach disk first while this one waits for another channel.
        if (!append_only || (!direct_edf() && static_cast<int>(slot) <= flushed_through)) return nullptr;
        return &changed_samples;
    }

    // An entirely missing quarter yields no valid runs for the store to
    // check. Remember the published quarters covered by the resumed plan.
    void expect_replay(const ReportReadPlan &execution) {
        for (size_t i = 0; i < execution.mapping_count(); ++i) {
            const auto &mapping = *execution.mapping(i);
            if (mapping.series.signal != track.signal ||
                mapping.series.sample_interval_ms != 40) continue;

            const auto &source = execution.source_progress(mapping);
            const auto format = ReportSignalStoreTrack::format_for(
                mapping.series, &mapping.layout.scale, source.file_start_ms);
            if (!track.same_format(format)) continue;

            const auto &window = mapping.output_window;
            if (execution.continuous_append() &&
                window.start_ms > previous_full.last_valid_sample_ms) {
                continue;
            }

            const size_t first = (window.start_ms - track.first_block_start_ms) /
                REPORT_SIGNAL_STORE_BLOCK_MS;
            const size_t last = (window.end_ms - 1 - track.first_block_start_ms) /
                REPORT_SIGNAL_STORE_BLOCK_MS;

            for (size_t slot = first; slot <= last && slot < track.block_slot_count; ++slot) {
                publication->pending_replay[slot / 8] |=
                    track.present_blocks[slot / 8] & (1u << (slot % 8));
            }
        }
    }
};

auto track_format_key(const ReportSignalStoreTrack &track) {
    return std::tie(track.signal, track.sample_interval_ms, track.grid_phase_ms,
                    track.value_scale, track.value_offset, track.missing_value);
}

struct TrackCoverage {
    ReportSignalStoreTrack format;
    uint16_t session = 0;
    uint64_t expected = 0;
};

void destroy_bundle(ReportSignalStoreBundle *bundle) {
    if (!bundle) return;
    bundle->~ReportSignalStoreBundle();
    Memory::free(bundle);
}

void add_csr_duration(const ReportEventRecord &event, uint64_t &csr_duration_ms) {
    if (static_cast<ReportEventCode>(event.code) == ReportEventCode::Csr &&
        event.duration_ms > 0) {
        const uint64_t duration = static_cast<uint64_t>(event.duration_ms);
        csr_duration_ms = csr_duration_ms > UINT64_MAX - duration
            ? UINT64_MAX
            : csr_duration_ms + duration;
    }
}

void apply_daily_summary(ReportSignalStoreNight &night, const NightCatalogRecord &source,
                         uint64_t csr_duration_ms) {
    night.flags &= ~REPORT_SIGNAL_STORE_NIGHT_SUMMARY_AVAILABLE;
    if (source.metrics.valid_mask) night.flags |= REPORT_SIGNAL_STORE_NIGHT_SUMMARY_AVAILABLE;

    night.metrics = {};
    report_night_metrics_from_catalog(source.metrics, night.metrics);
    if (!source.metrics.has(NightCatalogMetric::DurationMinutes)) {
        const uint64_t minutes = (night.closed_therapy_duration_ms + 30000ULL) / 60000ULL;
        night.metrics.duration_minutes = minutes > UINT32_MAX
            ? UINT32_MAX
            : static_cast<uint32_t>(minutes);
    }

    night.settings = source.settings;
    night.daily_statistics = source.statistics;
    report_night_complete_metrics(
        night.metrics,
        night.events,
        night.statistics,
        night.requested_event_mask,
        night.missing_event_mask,
        csr_duration_ms);
}

}  // namespace

ReportSignalStoreMetadata ReportSignalStoreBuilder::refresh_daily_summary(
    const ReportSignalStoreMetadata &saved,
    const NightCatalogRecord &source,
    const ReportBuildCheckpointView &checkpoint) {
    // When STR drops its CSR value the same fallback as a fresh build needs
    // the event durations, not the previously published STR total.
    uint64_t csr_duration_ms = 0;
    if (!source.metrics.has(NightCatalogMetric::CsrMinutes)) {
        ReportSignalStoreEventFileView events;
        if (!ReportSignalStoreEventCodec::inspect(
                checkpoint.events, checkpoint.events_size, events) ||
            events.sleep_day != source.sleep_day ||
            events.source_revision != saved.view.night.data_revision() ||
            events.generation != saved.view.night.generation) return {};

        for (size_t i = 0; i < events.event_count; ++i) {
            ReportEventRecord event;
            if (!ReportSignalStoreEventCodec::event(events, i, event)) return {};
            add_csr_duration(event, csr_duration_ms);
        }
    }

    auto night = saved.view.night;
    night.source_revision = source.source_revision;
    night.source_flags = source.source_flags;
    apply_daily_summary(night, source, csr_duration_ms);
    return ReportSignalStoreNightCodec::with_daily_summary(saved, night);
}

struct ReportSignalStoreBuilder::Runtime {
    ReportArtifactRequest request;
    const ReportReadPlan *plan = nullptr;
    std::shared_ptr<const ReportReadPlan> execution_plan;
    // The published track views still borrow the original sample indexes.
    std::shared_ptr<const LargeByteBuffer> previous_metadata;
    ReportSignalStoreMetadata recovery;
    TrackWork *tracks = nullptr;
    size_t track_count = 0;
    size_t track_capacity = 0;
    size_t last_track = SIZE_MAX;
    ReportSourceId last_source = ReportSourceId::Summary;
    bool last_original = false;
    std::vector<TrackCoverage, LargeAllocator<TrackCoverage>> coverage;
    ReportEventRecord *events = nullptr;
    size_t event_count = 0;
    size_t event_capacity = 0;
    int64_t first_block_start_ms = 0;
    uint16_t block_slot_count = 0;
    uint32_t store_generation = 0;
    ReportMetricAccumulator closed_metrics;
    ReportSessionStatistics session_statistics;
    struct BreathSpan {
        EdfReportSeriesSpan samples;
        size_t track = SIZE_MAX;
        uint16_t session = 0;
    };
    std::vector<BreathSpan, LargeAllocator<BreathSpan>> inspiration_spans;
    std::vector<BreathSpan, LargeAllocator<BreathSpan>> ie_spans;
    int64_t closed_before_ms = 0;
    uint8_t checkpoint_slot = 1;
    bool fixed_signal_headers = true;
    ReportBuildCheckpointInput previous_checkpoint;
    bool active = false;
    std::shared_ptr<ReportSignalStoreBundle> completed;
    EdfSignalScale scales[static_cast<size_t>(ReportSignalId::Count)];
    bool configured[static_cast<size_t>(ReportSignalId::Count)] = {};
    size_t merge_track = 0;
    size_t merge_slot = 0;
    bool merge_pending = false;
    size_t writing_track = SIZE_MAX;
    size_t writing_slot = 0;
    size_t writing_count = 0;
    bool completed_blocks_pending = false;
    size_t buffered_bytes = 0;
    bool flushing_partial = false;
    int64_t count_from_ms = 0;
    int64_t append_from_ms = 0;

    bool awaiting_replay(bool final_flush) const {
        for (size_t i = 0; i < track_count; ++i) {
            const auto &work = tracks[i];
            if (!work.direct_edf()) continue;

            // A channel with no valid samples in the next quarter still
            // has an open block, even if its peers have moved on.
            if (!final_flush && work.newest_slot >= 0 &&
                work.publication->published.block_present(work.newest_slot)) return true;

            for (const auto pending : work.publication->pending_replay) {
                if (pending) return true;
            }
        }
        return false;
    }

    void group_rewrites(size_t first, size_t slot, bool include_partial, bool final_flush) {
        // Only blocks already waiting for this flush can share its marker.
        // Later arrivals start their own group. The store borrows the links
        // until this write completes, before the next flush can start.
        auto &head = tracks[first].publication->rewrite;
        head.next = nullptr;
        for (size_t i = first + 1; i < track_count; ++i) {
            auto &work = tracks[i];
            if (!work.publication || !work.publication->published.block_present(slot) ||
                work.track.first_block_start_ms != tracks[first].track.first_block_start_ms ||
                !work.ready_to_flush(slot, include_partial, final_flush)) continue;

            const auto *changed = work.changes(slot, plan->continuous_append());
            if (!work.track.block_write_window(slot, changed).valid()) continue;

            auto &member = work.publication->rewrite;
            member.next = head.next;
            head.next = &member;
        }
    }

    void release_track_blocks(TrackWork &track) {
        track.spare_block.reset();
        for (size_t slot = 0;
             slot < REPORT_SIGNAL_STORE_MAX_BLOCKS;
             ++slot) {
            track.blocks[slot].reset();
        }
        Memory::free(track.sessions_seen);
        track.sessions_seen = nullptr;
    }

    void clear_work() {
        for (size_t i = 0; i < track_count; ++i) {
            release_track_blocks(tracks[i]);
            LargeObject::destroy(tracks[i].tail_metrics);
        }
        for (size_t i = 0; i < track_capacity; ++i) {
            tracks[i].~TrackWork();
        }
        Memory::free(tracks);
        tracks = nullptr;
        track_count = 0;
        track_capacity = 0;
        last_track = SIZE_MAX;
        decltype(coverage){}.swap(coverage);

        Memory::free(events);
        events = nullptr;
        event_count = 0;
        event_capacity = 0;

        closed_metrics.clear();
        session_statistics.clear();
        decltype(inspiration_spans)().swap(inspiration_spans);
        decltype(ie_spans)().swap(ie_spans);
        closed_before_ms = 0;
        checkpoint_slot = 1;
        previous_checkpoint = {};

        request = {};
        plan = nullptr;
        execution_plan.reset();
        previous_metadata.reset();
        recovery = {};
        first_block_start_ms = 0;
        block_slot_count = 0;
        store_generation = 0;
        active = false;
        memset(configured, 0, sizeof(configured));
        merge_track = 0;
        merge_slot = 0;
        merge_pending = false;
        writing_track = SIZE_MAX;
        writing_slot = 0;
        writing_count = 0;
        completed_blocks_pending = false;
        buffered_bytes = 0;
        flushing_partial = false;
        count_from_ms = 0;
        append_from_ms = 0;
    }

    bool reserve_events(size_t required) {
        if (required <= event_capacity) return true;

        size_t next = event_capacity ? event_capacity * 2
                                     : INITIAL_EVENT_CAPACITY;
        if (next < required) next = required;
        if (next > SIZE_MAX / sizeof(ReportEventRecord)) return false;

        void *storage = Memory::realloc_large(
            events, next * sizeof(ReportEventRecord), false);
        if (!storage) return false;

        events = static_cast<ReportEventRecord *>(storage);
        event_capacity = next;
        return true;
    }

    bool prepare_tail(TrackWork &work) {
        if (work.tail_metrics) return true;
        work.tail_metrics = LargeObject::create<ReportMetricAccumulator>();
        return work.tail_metrics &&
            work.tail_metrics->begin(report_signal_bit(work.track.signal));
    }

    void trim_spares(size_t incoming_bytes = 0) {
        const size_t budget = block_buffer_budget();
        while (buffered_bytes + incoming_bytes > budget) {
            TrackWork *smallest = nullptr;
            for (size_t i = 0; i < track_count; ++i) {
                auto &candidate = tracks[i];
                if (candidate.spare_block && (!smallest ||
                    candidate.spare_block->size() < smallest->spare_block->size())) {
                    smallest = &candidate;
                }
            }
            if (!smallest) break;

            buffered_bytes -= smallest->spare_block->size();
            smallest->spare_block.reset();
        }
    }

    bool ensure_block(TrackWork &work,
                          size_t slot,
                          uint32_t samples_per_block,
                          const char *&failure) {
        if (work.blocks[slot]) return true;

        const size_t bytes = work.direct_edf() ? ReportEdfQuarter::working_bytes(work.track.storage)
            : static_cast<size_t>(samples_per_block) * sizeof(int16_t);
        if (work.spare_block) {
            work.blocks[slot] = std::move(work.spare_block);
        } else {
            trim_spares(bytes);
            work.blocks[slot] = LargeByteBuffer::allocate_shared(bytes);
            if (work.blocks[slot]) buffered_bytes += bytes;
        }
        if (!work.blocks[slot]) {
#ifdef ARDUINO
            const MemoryStatus memory = Memory::status();
            Log::logf(CAT_REPORT, LOG_WARN,
                      "alloc site=signal_block bytes=%u buffered=%u tracks=%u signal=%u "
                      "slot=%u free=%u largest=%u heap=%u\n",
                      static_cast<unsigned>(bytes),
                      static_cast<unsigned>(buffered_bytes),
                      static_cast<unsigned>(track_count),
                      static_cast<unsigned>(work.track.signal),
                      static_cast<unsigned>(slot),
                      static_cast<unsigned>(memory.psram_free),
                      static_cast<unsigned>(memory.psram_max_alloc),
                      static_cast<unsigned>(memory.heap_free));
#endif
            failure = "report_signal_store_block_allocation_failed";
            return false;
        }
        if (work.track.has_level(ReportSignalStoreLevel::Raw)) {
            std::fill_n(reinterpret_cast<int16_t *>(work.blocks[slot]->data()),
                        samples_per_block, work.track.missing_value);
        }

        if (work.direct_edf()) {
            ReportEdfQuarter::clear(*work.blocks[slot], work.track.missing_value);
            work.publication->pending_replay[slot / 8] &= ~(1u << (slot % 8));
        }

        if (work.track.present_blocks[slot / 8] & (1u << (slot % 8))) {
            return true;
        }
        for (size_t later = slot + 1;
             later < block_slot_count;
             ++later) {
            if (work.written_blocks[later / 8] & (1u << (later % 8))) {
                failure = "report_signal_store_rebuild_required";
                return false;
            }
        }
        work.track.present_blocks[slot / 8] |=
            static_cast<uint8_t>(1u << (slot % 8));
        ++work.track.present_block_count;
        return true;
    }

    bool append_raw_range(uint16_t session_index,
                          const ReportSeriesDescriptor &series,
                          TrackWork &work,
                          size_t slot,
                          uint32_t sample_index,
                          uint32_t count,
                          int64_t first_timestamp_ms,
                          const uint8_t *raw_bytes,
                          const EdfSignalScale *scale,
                          int32_t single_canonical_value,
                          const char *&failure) {
        const uint32_t samples_per_block = static_cast<uint32_t>(
            REPORT_SIGNAL_STORE_BLOCK_MS / series.sample_interval_ms);
        const int64_t last_timestamp_ms = first_timestamp_ms +
            static_cast<int64_t>(count - 1) * series.sample_interval_ms;

        const bool write_sample = static_cast<int>(slot) >= work.append_slot;
        if (write_sample && !ensure_block(
                work, slot, samples_per_block, failure)) {
            return false;
        }
        if (write_sample) {
            // Replay the whole run for envelopes and statistics. Only samples
            // past this source's published end can change the stored plot.
            if (plan->continuous_append() && last_timestamp_ms >= append_from_ms) {
                auto &changed = work.changed_samples;
                const int64_t first = first_timestamp_ms >= append_from_ms
                    ? first_timestamp_ms
                    : first_grid_sample(append_from_ms, series.sample_interval_ms,
                                        work.track.grid_phase_ms);
                if (!changed.valid() || first < changed.start_ms) changed.start_ms = first;
                changed.end_ms = std::max(changed.end_ms, last_timestamp_ms + 1);
            }

            if (work.direct_edf()) {
                ReportEdfQuarter::accept(*work.blocks[slot], work.track.missing_value,
                                         sample_index, raw_bytes, count);
            }
            if (work.track.has_level(ReportSignalStoreLevel::Raw)) {
                memcpy(work.blocks[slot]->data() + sample_index * sizeof(int16_t),
                       raw_bytes, static_cast<size_t>(count) * 2);
            }

            if (work.newest_slot >= 0 &&
                static_cast<int>(slot) > work.newest_slot) {
                completed_blocks_pending = true;
            }
            work.newest_slot = std::max(work.newest_slot,
                                        static_cast<int>(slot));
        }

        work.last_accepted_ms = last_timestamp_ms;
        work.last_slot = slot;
        work.next_sample_index = sample_index + count;

        // A late source can end inside an already counted quarter. Replay
        // its prefix for the plot, keeping the checkpoint's statistics.
        if (first_timestamp_ms < count_from_ms) {
            if (last_timestamp_ms < count_from_ms) return true;

            const auto interval = series.sample_interval_ms;
            const uint32_t skip = (count_from_ms - first_timestamp_ms + interval - 1) / interval;
            first_timestamp_ms += skip * interval;
            raw_bytes += skip * 2;
            count -= skip;
        }

        const uint32_t closed_count =
            last_timestamp_ms < closed_before_ms
                ? count
                : (first_timestamp_ms < closed_before_ms
                       ? static_cast<uint32_t>(
                             (closed_before_ms - first_timestamp_ms - 1) /
                                 series.sample_interval_ms + 1)
                       : 0);
        if (closed_count > 0) {
            if (work.closed.valid_sample_count == 0) {
                work.closed.first_valid_sample_ms = first_timestamp_ms;
            }
            work.closed.last_valid_sample_ms = first_timestamp_ms +
                static_cast<int64_t>(closed_count - 1) * series.sample_interval_ms;
            work.closed.valid_sample_count += closed_count;
        }

        const ReportMetricAccumulator::Channel channel(series.signal);
        if (channel.tracked()) {
            if (closed_count < count && !prepare_tail(work)) {
                failure = "report_signal_store_tail_allocation_failed";
                return false;
            }

            const uint32_t interval = series.sample_interval_ms;
            const uint32_t last_duration = std::min<int64_t>(interval,
                plan->session(session_index)->output_window.end_ms - last_timestamp_ms);
            const uint32_t full_duration_count = count - (last_duration != interval);
            const int32_t multiplier = report_series_unit_multiplier(series);

            for (uint32_t i = 0; i < count;) {
                const bool closed = i < closed_count;
                uint32_t end = closed ? closed_count : count;
                if (i < full_duration_count) end = std::min(end, full_duration_count);

                const uint32_t duration = i < full_duration_count ? interval : last_duration;
                auto &metrics = closed ? closed_metrics : *work.tail_metrics;
                auto *part = duration ? session_statistics.contribution(
                    session_index, duration, series.signal, closed) : nullptr;
                if (duration && !part) {
                    failure = "report_session_statistics_allocation_failed";
                    return false;
                }

                for (; i < end; ++i) {
                    const int32_t value = scale ? report_scale_value_milli(multiplier,
                        edf_report_physical_value_milli(*scale, edf_read_i16_le_sample(raw_bytes, i)))
                        : single_canonical_value;
                    const uint16_t bin = channel.bin(value);
                    if (!metrics.accept(channel, bin, value, duration)) {
                        failure = "report_signal_store_metrics_allocation_failed";
                        return false;
                    }
                    if (part && !part->accept(channel, bin, value, duration)) {
                        failure = "report_session_statistics_allocation_failed";
                        return false;
                    }
                }
            }
        }

        ReportSignalStoreTrack &track = work.track;
        if (track.valid_sample_count == 0) {
            track.first_valid_sample_ms = first_timestamp_ms;
        }
        track.last_valid_sample_ms = last_timestamp_ms;
        track.valid_sample_count += count;

        if (!work.source_present && !work.sessions_seen[session_index]) {
            work.sessions_seen[session_index] = 1;
            const ReportReadSession *session = plan->session(session_index);
            const uint64_t expected = expected_samples(
                session->output_window, series.sample_interval_ms,
                track.grid_phase_ms);
            if (track.expected_sample_count > UINT64_MAX - expected) {
                failure = "report_signal_store_coverage_overflow";
                return false;
            }
            track.expected_sample_count += expected;
        }
        return true;
    }

    bool prepare_expected_coverage(const ReportReadPlan &full) {
        try {
            coverage.reserve(full.mapping_count());
        } catch (const std::bad_alloc &) {
            return false;
        }

        int64_t through = 0;
        for (size_t i = 0; i < full.session_count(); ++i) {
            through = std::max(through, full.session(i)->output_window.end_ms);
        }

        const bool capture = full.night().source_flags & NIGHT_CATALOG_SOURCE_ACTIVE_CAPTURE;
        closed_before_ms = capture ? through : align_block_start(through);

        for (size_t op = 0; op < full.operation_count(); ++op) {
            const auto &operation = *full.operation(op);
            const bool edf = operation.kind == ReportReadOperationKind::Numeric;
            if (!edf && operation.kind != ReportReadOperationKind::FallbackSeries) {
                continue;
            }

            const auto &session = full.session(operation.session_index)->output_window;
            const auto *file = edf ? full.source_file(operation) : nullptr;
            const int64_t origin = file
                ? file->record_start_ms
                : full.fallback_section(operation)->coverage.start_ms;

            // Count a clipped sample in the published report but leave it
            // in the replaceable tail until its full duration is known.
            if (capture && file && session.end_ms == through) {
                const int64_t tail = (through - origin) % CAPTURE_SAMPLE_GRID_MS;
                closed_before_ms = std::min(closed_before_ms, through - tail);
            }

            size_t count = 0;
            const auto *mappings = full.mappings(operation, count);
            for (size_t m = 0; m < count; ++m) {
                const auto &mapping = mappings[m];
                const auto interval = mapping.series.sample_interval_ms;
                if (interval < 40 || REPORT_SIGNAL_STORE_BLOCK_MS % interval != 0) {
                    return false;
                }

                TrackCoverage entry;
                entry.format = ReportSignalStoreTrack::format_for(
                    mapping.series, edf ? &mapping.layout.scale : nullptr, origin);
                entry.session = operation.session_index;
                entry.expected = expected_samples(session, interval, entry.format.grid_phase_ms);
                coverage.push_back(entry);
            }
        }

        // Finalization can land in the same quarter as the last capture.
        // Its checkpoint has already folded those samples into the totals.
        closed_before_ms = std::max(closed_before_ms, previous_checkpoint.view.closed_before_ms);

        std::sort(coverage.begin(), coverage.end(),
                  [](const TrackCoverage &a, const TrackCoverage &b) {
            const auto ak = track_format_key(a.format);
            const auto bk = track_format_key(b.format);
            return ak == bk ? a.session < b.session : ak < bk;
        });

        size_t unique = 0;
        for (const auto &entry : coverage) {
            if (unique && coverage[unique - 1].format.same_format(entry.format)) {
                auto &previous = coverage[unique - 1];
                if (previous.session == entry.session) continue;
                if (previous.expected > UINT64_MAX - entry.expected) return false;
                previous.expected += entry.expected;
                previous.session = entry.session;
            } else {
                coverage[unique++] = entry;
            }
        }
        coverage.resize(unique);
        // The small profile splits EDF into many reads. Release the
        // per-mapping scratch before allocating the active quarters.
        if (unique * 2 < coverage.capacity()) coverage.shrink_to_fit();
        return true;
    }

    void set_expected_coverage(TrackWork &work) const {
        const auto found = std::lower_bound(
            coverage.begin(), coverage.end(), work.track,
            [](const TrackCoverage &entry, const ReportSignalStoreTrack &track) {
                return track_format_key(entry.format) < track_format_key(track);
            });
        work.source_present = found != coverage.end() &&
            found->format.same_format(work.track);
        if (work.source_present) work.track.expected_sample_count = found->expected;
    }
};

ReportSignalStoreBuilder::ReportSignalStoreBuilder() :
    runtime_(LargeObject::create<Runtime>()) {}

ReportSignalStoreBuilder::~ReportSignalStoreBuilder() {
    if (runtime_) runtime_->clear_work();
    LargeObject::destroy(runtime_);
}

void ReportSignalStoreBuilder::begin(ReportSignalStoreService &store) {
    store_ = &store;
}

const ReportSignalStoreMetadata *ReportSignalStoreBuilder::recovery_metadata() const {
    if (!runtime_ || !runtime_->recovery.metadata ||
        !(runtime_->recovery.view.night.flags & REPORT_SIGNAL_STORE_NIGHT_REBUILD_PLOTS)) {
        return nullptr;
    }
    return &runtime_->recovery;
}

bool ReportSignalStoreBuilder::begin_build(
    const ReportArtifactRequest &request,
    const ReportReadPlan &plan,
    uint32_t store_generation,
    const ReportSignalStoreMetadata &previous,
    const ReportBuildCheckpointInput &checkpoint_input,
    std::shared_ptr<const ReportReadPlan> execution_plan,
    StorageWritePayload previous_sessions) {
    invalid_session_statistics_ = false;
    failure_reason_ = nullptr;
    if (!runtime_) {
        failure_reason_ = "report_signal_store_runtime_unavailable";
        return false;
    }

    runtime_->clear_work();
    runtime_->completed.reset();
    if (!request.ticket.valid() || request.artifact != plan.key() ||
        store_generation == 0) {
        failure_reason_ = "report_signal_store_request_invalid";
        return false;
    }

    const int64_t first_block = align_block_start(
        plan.night().day_start_ms);
    const int64_t last_block = align_block_start(
        plan.night().day_end_ms - 1);
    const int64_t slot_count =
        (last_block - first_block) / REPORT_SIGNAL_STORE_BLOCK_MS + 1;
    if (slot_count <= 0 ||
        slot_count > static_cast<int64_t>(REPORT_SIGNAL_STORE_MAX_BLOCKS)) {
        failure_reason_ = "report_signal_store_day_layout_invalid";
        return false;
    }

    const auto &previous_night = previous.view;
    const auto &checkpoint = checkpoint_input.view;
    const auto &checkpoint_bytes = checkpoint_input.bytes;

    runtime_->checkpoint_slot = previous_night.night.checkpoint_slot == 1
        ? 2 : 1;
    runtime_->previous_checkpoint = checkpoint_input;
    runtime_->previous_metadata = previous.metadata;
    runtime_->recovery = previous;
    runtime_->fixed_signal_headers = !previous.metadata || previous_night.night.fixed_signal_headers;

    const size_t capacity = previous_night.night.track_count;
    if (capacity > 0) {
        if (capacity > SIZE_MAX / sizeof(TrackWork)) {
            failure_reason_ = "report_signal_store_track_count_invalid";
            return false;
        }

        runtime_->tracks = static_cast<TrackWork *>(Memory::alloc_large(
            capacity * sizeof(TrackWork), false));
        if (!runtime_->tracks) {
            failure_reason_ = "report_signal_store_track_allocation_failed";
            return false;
        }
        for (size_t i = 0; i < capacity; ++i) {
            new (&runtime_->tracks[i]) TrackWork();
        }
        runtime_->track_capacity = capacity;
    }

    for (size_t i = 0; i < previous_night.night.track_count; ++i) {
        TrackWork &work = runtime_->tracks[runtime_->track_count++];
        previous_night.track(i, work.track);
        if (work.track.presence) {
            work.publication.reset(LargeObject::create<ReportTrackPublication>());
            if (!work.publication) {
                failure_reason_ = "report_presence_allocation_failed";
                return false;
            }

            auto &state = *work.publication;
            state.published = work.track;
            state.recovery = &runtime_->recovery;
            state.rewrite.metadata_index = i;
            state.direct_edf = execution_plan && execution_plan->direct_25hz(work.track.signal);
            memcpy(state.index.bytes, work.track.presence, sizeof(state.index.bytes));
            work.track.presence = state.index.bytes;
        }

        memcpy(work.written_blocks, work.track.present_blocks,
               sizeof(work.written_blocks));
        work.file_exists = true;
        work.recount_samples = !checkpoint_bytes;
        work.append_slot = static_cast<int>(
            (align_block_start(work.track.last_valid_sample_ms) - first_block) /
            REPORT_SIGNAL_STORE_BLOCK_MS);
        if (checkpoint_bytes) {
            work.previous_full.valid_sample_count = work.track.valid_sample_count;
            work.previous_full.first_valid_sample_ms = work.track.first_valid_sample_ms;
            work.previous_full.last_valid_sample_ms = work.track.last_valid_sample_ms;
            checkpoint.track(i, work.closed);
            work.track.valid_sample_count = work.closed.valid_sample_count;
            work.track.first_valid_sample_ms = work.closed.first_valid_sample_ms;
            work.track.last_valid_sample_ms = work.closed.last_valid_sample_ms;
            // A lagging source can still extend before another source's tail.
            // The planner's per-source cursor controls which samples arrive.
            work.append_slot = 0;
        }
        work.track.source_revision = plan.night().source_revision;

        work.sessions_seen = static_cast<uint8_t *>(Memory::calloc_large(
            plan.session_count(), sizeof(uint8_t), false));

        if (!work.sessions_seen) {
            failure_reason_ = "report_signal_store_session_map_failed";
            return false;
        }
    }

    runtime_->request = request;
    runtime_->execution_plan = std::move(execution_plan);
    runtime_->plan = runtime_->execution_plan ? runtime_->execution_plan.get() : &plan;
    runtime_->first_block_start_ms = first_block;
    runtime_->block_slot_count = static_cast<uint16_t>(slot_count);
    runtime_->store_generation = store_generation;
    if (!runtime_->prepare_expected_coverage(plan)) {
        failure_reason_ = "report_signal_store_coverage_prepare_failed";
        return false;
    }
    uint32_t retained_signals = 0;
    for (size_t i = 0; i < runtime_->track_count; ++i) {
        auto &work = runtime_->tracks[i];
        runtime_->set_expected_coverage(work);
        if (work.direct_edf()) work.expect_replay(*runtime_->execution_plan);
        if (!work.source_present) retained_signals |= report_signal_bit(work.track.signal);
    }

    if (checkpoint_bytes) {
        const auto status = previous_sessions
            ? runtime_->session_statistics.resume(std::move(previous_sessions), retained_signals,
                  runtime_->closed_before_ms > checkpoint.closed_before_ms, runtime_->plan)
            : ReportSnapshotStatus::Invalid;

        if (status != ReportSnapshotStatus::Ready) {
            invalid_session_statistics_ = status == ReportSnapshotStatus::Invalid;
            failure_reason_ = "report_session_statistics_resume_failed";
            return false;
        }
    }

    if (!runtime_->closed_metrics.begin(
            plan, checkpoint_bytes ? checkpoint.metrics : nullptr,
            checkpoint.metrics_size)) {
        failure_reason_ = "report_signal_store_metrics_allocation_failed";
        runtime_->clear_work();
        return false;
    }

    if (checkpoint_bytes) {
        ReportSignalStoreEventFileView old_events;
        if (!ReportSignalStoreEventCodec::inspect(
                checkpoint.events, checkpoint.events_size, old_events) ||
            !runtime_->reserve_events(old_events.event_count)) {
            failure_reason_ = "report_signal_store_checkpoint_events_invalid";
            return false;
        }
        for (size_t i = 0; i < old_events.event_count; ++i) {
            ReportSignalStoreEventCodec::event(
                old_events, i, runtime_->events[runtime_->event_count++]);
        }
    }
    runtime_->active = true;
    return true;
}

bool ReportSignalStoreBuilder::configure_series(
    const ReportSeriesDescriptor &series, const EdfSignalScale &scale) {
    const size_t index = static_cast<size_t>(series.signal);
    if (!runtime_ || !runtime_->active ||
        index >= static_cast<size_t>(ReportSignalId::Count)) {
        return false;
    }
    if (scale.digital_min == INT16_MIN && scale.digital_max == INT16_MAX) {
        failure_reason_ = "report_signal_store_no_missing_value";
        return false;
    }

    runtime_->scales[index] = scale;
    runtime_->configured[index] = true;
    runtime_->last_track = SIZE_MAX;
    return true;
}

bool ReportSignalStoreBuilder::accept_series(
    uint16_t session_index,
    const ReportSeriesDescriptor &series,
    const ReportSeriesSample &sample) {
    if (!runtime_ || !runtime_->active || !runtime_->plan) {
        failure_reason_ = "report_signal_store_series_context_invalid";
        return false;
    }

    const ReportReadSession *session = runtime_->plan->session(session_index);
    const uint32_t signal_bit = report_signal_bit(series.signal);
    if (!session || signal_bit == 0 || series.sample_interval_ms < 40 ||
        (REPORT_SIGNAL_STORE_BLOCK_MS % series.sample_interval_ms) != 0 ||
        sample.timestamp_ms < session->output_window.start_ms ||
        sample.timestamp_ms >= session->output_window.end_ms) {
        failure_reason_ = "report_signal_store_series_invalid";
        return false;
    }

    return accept_prepared_sample(session_index, series, sample);
}

bool ReportSignalStoreBuilder::accept_prepared_sample(
    uint16_t session_index,
    const ReportSeriesDescriptor &series,
    const ReportSeriesSample &sample) {
    const size_t signal_index = static_cast<size_t>(series.signal);
    const bool original = sample.raw_valid && runtime_->configured[signal_index];
    uint32_t phase = 0;
    bool sequential = false;
    if (runtime_->last_track < runtime_->track_count) {
        const TrackWork &previous = runtime_->tracks[runtime_->last_track];
        sequential = previous.last_accepted_ms >= 0 &&
            previous.track.signal == series.signal &&
            previous.track.sample_interval_ms == series.sample_interval_ms &&
            sample.timestamp_ms - previous.last_accepted_ms ==
                series.sample_interval_ms;
        if (sequential) phase = previous.track.grid_phase_ms;
    }
    if (!sequential) {
        phase = report_grid_phase(sample.timestamp_ms, series.sample_interval_ms);
    }

    TrackWork *work = nullptr;
    if (runtime_->last_track < runtime_->track_count &&
        runtime_->last_source == series.source &&
        runtime_->last_original == original) {
        TrackWork &previous = runtime_->tracks[runtime_->last_track];
        if (previous.track.signal == series.signal &&
            previous.track.sample_interval_ms == series.sample_interval_ms &&
            previous.track.grid_phase_ms == phase) {
            work = &previous;
        }
    }

    std::optional<ReportSignalStoreTrack> format;
    if (!work) {
        format = ReportSignalStoreTrack::format_for(
            series, original ? &runtime_->scales[signal_index] : nullptr,
            sample.timestamp_ms);
        for (size_t i = 0; i < runtime_->track_count; ++i) {
            if (runtime_->tracks[i].track.same_format(*format)) {
                work = &runtime_->tracks[i];
                break;
            }
        }
    }

    if (!work) {
        if (runtime_->track_count >= runtime_->track_capacity) {
            const size_t next = std::max<size_t>(8, runtime_->track_capacity * 2);
            if (next > UINT16_MAX || next > SIZE_MAX / sizeof(TrackWork)) {
                failure_reason_ = "report_signal_store_track_capacity_exceeded";
                return false;
            }

            auto *tracks = static_cast<TrackWork *>(Memory::alloc_large(
                next * sizeof(TrackWork), false));
            if (!tracks) {
                failure_reason_ = "report_signal_store_track_allocation_failed";
                return false;
            }

            for (size_t i = 0; i < runtime_->track_capacity; ++i) {
                new (&tracks[i]) TrackWork(std::move(runtime_->tracks[i]));
                runtime_->tracks[i].~TrackWork();
            }
            for (size_t i = runtime_->track_capacity; i < next; ++i) {
                new (&tracks[i]) TrackWork();
            }
            Memory::free(runtime_->tracks);
            runtime_->tracks = tracks;
            runtime_->track_capacity = next;
        }

        work = &runtime_->tracks[runtime_->track_count++];
        work->track.sleep_day = runtime_->plan->night().sleep_day;
        work->track.source_revision =
            runtime_->plan->night().source_revision;
        work->track.signal = series.signal;
        work->track.unit = report_signal_store_unit(series.signal);
        work->track.lod_mask = lod_mask(series.sample_interval_ms);
        work->track.block_slot_count = runtime_->block_slot_count;
        work->track.generation = runtime_->store_generation;
        work->track.fixed_header = runtime_->fixed_signal_headers;
        work->track.sample_interval_ms = series.sample_interval_ms;
        if (original && series.sample_interval_ms == 40) {
            work->publication.reset(LargeObject::create<ReportTrackPublication>());
            if (!work->publication) {
                failure_reason_ = "report_presence_allocation_failed";
                return false;
            }

            work->publication->direct_edf = runtime_->plan->direct_25hz(series.signal);
            work->track.storage = work->publication->direct_edf &&
                report_edf_detail_signal(series.signal) &&
                (runtime_->plan->night().source_flags & NIGHT_CATALOG_SOURCE_EDF)
                ? ReportSampleStorage::Edf : ReportSampleStorage::RawWithPresence;
            work->track.presence = work->publication->index.bytes;
        }

        work->track.value_scale = format->value_scale;
        work->track.value_offset = format->value_offset;
        work->track.missing_value = format->missing_value;
        work->track.grid_phase_ms = phase;
        work->track.first_block_start_ms =
            runtime_->first_block_start_ms;
        for (size_t i = 0; i + 1 < runtime_->track_count; ++i) {
            const auto &other = runtime_->tracks[i].track;
            if (other.signal == series.signal &&
                other.sample_interval_ms == series.sample_interval_ms) {
                // A new scale can add another track during append. Keep
                // the same detail source as the older tracks of this signal.
                if (work->track.storage == ReportSampleStorage::Edf &&
                    other.has_level(ReportSignalStoreLevel::Raw)) {
                    work->track.storage = ReportSampleStorage::RawWithPresence;
                }

                work->track.track_index = std::max<uint16_t>(
                    work->track.track_index, other.track_index + 1);
            }
        }

        work->sessions_seen = static_cast<uint8_t *>(Memory::calloc_large(
            runtime_->plan->session_count(), sizeof(uint8_t), false));

        if (!work->sessions_seen) {
            failure_reason_ = "report_signal_store_session_map_failed";
            return false;
        }
        runtime_->set_expected_coverage(*work);
    }

    runtime_->last_track = static_cast<size_t>(work - runtime_->tracks);
    runtime_->last_source = series.source;
    runtime_->last_original = original;
    const float scale = work->track.value_scale;
    const float offset = work->track.value_offset;
    const int16_t missing = work->track.missing_value;

    if (work->recount_samples) {
        work->track.valid_sample_count = 0;
        if (!work->source_present) work->track.expected_sample_count = 0;
        work->track.first_valid_sample_ms = 0;
        work->track.last_valid_sample_ms = 0;
        work->recount_samples = false;
    }

    if (sample.timestamp_ms == work->last_accepted_ms) return true;
    if (sample.timestamp_ms < work->last_accepted_ms) {
        failure_reason_ = "report_signal_store_nonchronological_source";
        return false;
    }
    const uint32_t samples_per_block = static_cast<uint32_t>(
        REPORT_SIGNAL_STORE_BLOCK_MS / series.sample_interval_ms);

    size_t slot = work->last_slot;
    uint32_t sample_index = work->next_sample_index;
    if (work->last_accepted_ms < 0 ||
        sample.timestamp_ms - work->last_accepted_ms !=
            series.sample_interval_ms ||
        sample_index >= samples_per_block) {
        const int64_t block_start = align_block_start(sample.timestamp_ms);
        const int64_t slot_value =
            (block_start - runtime_->first_block_start_ms) /
            REPORT_SIGNAL_STORE_BLOCK_MS;
        if (block_start < runtime_->first_block_start_ms || slot_value < 0 ||
            slot_value >= runtime_->block_slot_count) {
            failure_reason_ = "report_signal_store_sample_outside_night";
            return false;
        }
        slot = static_cast<size_t>(slot_value);

        const int64_t first_sample = first_grid_sample(
            block_start, series.sample_interval_ms, phase);
        const int64_t sample_delta = sample.timestamp_ms - first_sample;
        if (sample_delta < 0 || (sample_delta % series.sample_interval_ms) != 0) {
            failure_reason_ = "report_signal_store_sample_grid_invalid";
            return false;
        }
        sample_index = static_cast<uint32_t>(
            sample_delta / series.sample_interval_ms);
        if (sample_index >= samples_per_block) {
            failure_reason_ = "report_signal_store_sample_index_invalid";
            return false;
        }
    }
    const bool metrics_needed =
        report_signal_has_metric_consumer(series.signal);
    const int32_t canonical_value = !sample.raw_valid || metrics_needed
        ? report_series_canonical_value_milli(series, sample.value_milli)
        : 0;

    const long quantized = sample.raw_valid ? sample.raw
        : lround((canonical_value / 1000.0 - offset) / scale);
    if (quantized < INT16_MIN || quantized > INT16_MAX || quantized == missing) {
        failure_reason_ = "report_signal_store_value_invalid";
        return false;
    }
    const int16_t encoded = static_cast<int16_t>(quantized);
    uint8_t encoded_bytes[2];
    edf_write_i16_le(encoded_bytes, encoded);

    return runtime_->append_raw_range(
        session_index, series, *work, slot, sample_index, 1,
        sample.timestamp_ms, encoded_bytes, nullptr,
        metrics_needed ? canonical_value : 0, failure_reason_);
}

bool ReportSignalStoreBuilder::accept_raw_sample(
    uint16_t session_index,
    const ReportSeriesDescriptor &series,
    int64_t timestamp_ms,
    int16_t raw,
    const EdfSignalScale *scale) {
    ReportSeriesSample sample;
    sample.timestamp_ms = timestamp_ms;
    sample.raw = raw;
    sample.raw_valid = true;
    if (report_signal_has_metric_consumer(series.signal)) {
        const size_t signal_index = static_cast<size_t>(series.signal);
        sample.value_milli = edf_report_physical_value_milli(
            scale ? *scale : runtime_->scales[signal_index], raw);
    }
    return accept_prepared_sample(session_index, series, sample);
}

bool ReportSignalStoreBuilder::accept_raw_run(
    uint16_t session_index,
    const ReportSeriesDescriptor &series,
    const EdfReportSeriesSpan &span,
    size_t begin,
    size_t end) {
    TrackWork &work = runtime_->tracks[runtime_->last_track];
    const uint32_t samples_per_block = static_cast<uint32_t>(
        REPORT_SIGNAL_STORE_BLOCK_MS / series.sample_interval_ms);

    // The caller supplies a regular, valid run on this track's time grid.
    // Split only where it crosses a stored 15-minute block.
    while (begin < end) {
        const int64_t timestamp_ms = span.timestamp_at(begin);
        const int64_t block_start = align_block_start(timestamp_ms);
        const size_t slot = static_cast<size_t>(
            (block_start - runtime_->first_block_start_ms) /
                REPORT_SIGNAL_STORE_BLOCK_MS);
        const int64_t first_sample = first_grid_sample(
            block_start, series.sample_interval_ms, work.track.grid_phase_ms);
        const uint32_t sample_index = static_cast<uint32_t>(
            (timestamp_ms - first_sample) / series.sample_interval_ms);
        const uint32_t count = static_cast<uint32_t>(std::min(
            end - begin, static_cast<size_t>(samples_per_block - sample_index)));

        if (!runtime_->append_raw_range(
                session_index, series, work, slot, sample_index, count,
                timestamp_ms, span.data + begin * 2, &span.scale, 0,
                failure_reason_)) {
            return false;
        }
        begin += count;
    }
    return true;
}

bool ReportSignalStoreBuilder::accept_mapping_span(
    uint16_t session_index, const ReportReadMapping &mapping, const EdfReportSeriesSpan &span) {
    const auto &execution = runtime_->execution_plan;
    if (execution) {
        const auto &source = execution->source_progress(mapping);
        runtime_->append_from_ms = source.append_from_ms;
        if (mapping.series.sample_interval_ms == 40 &&
            execution->direct_25hz(mapping.series.signal)) {
            runtime_->count_from_ms = source.cursor_ms;
        }
    }

    const bool accepted = accept_series_span(session_index, mapping.series, span);
    runtime_->count_from_ms = 0;
    runtime_->append_from_ms = 0;
    return accepted;
}

bool ReportSignalStoreBuilder::accept_series_span(
    uint16_t session_index,
    const ReportSeriesDescriptor &series,
    const EdfReportSeriesSpan &span) {
    if (!runtime_ || !runtime_->active) {
        failure_reason_ = "report_signal_store_series_context_invalid";
        return false;
    }

    // Executor supplies a clipped EDF span for a configured plan mapping.
    // Missing words and chronological track placement are still checked here.

    const bool missing_minus_one = edf_digital_sample_is_missing(span.scale, -1);
    uint32_t first_valid = 0;
    while (first_valid < span.sample_count && missing_minus_one &&
           edf_read_i16_le_sample(span.data, first_valid) == -1) ++first_valid;
    if (first_valid == span.sample_count) return true;

    if (!accept_raw_sample(
            session_index, series, span.timestamp_at(first_valid),
            edf_read_i16_le_sample(span.data, first_valid), &span.scale)) {
        return false;
    }

    if (series.signal == ReportSignalId::InspiratoryDuration ||
        series.signal == ReportSignalId::IeRatio) {
        auto &spans = series.signal == ReportSignalId::InspiratoryDuration
            ? runtime_->inspiration_spans : runtime_->ie_spans;
        try {
            spans.push_back({span, runtime_->last_track, session_index});
        } catch (const std::bad_alloc &) {
            failure_reason_ = "report_signal_store_breath_allocation_failed";
            return false;
        }
    }

    const bool regular = static_cast<uint64_t>(span.samples_per_record) *
            series.sample_interval_ms == span.record_duration_ms;
    if (!regular) {
        for (uint32_t i = first_valid + 1; i < span.sample_count; ++i) {
            const auto raw = edf_read_i16_le_sample(span.data, i);
            if (missing_minus_one && raw == -1) continue;
            if (!accept_raw_sample(session_index, series, span.timestamp_at(i),
                                   raw, &span.scale)) {
                return false;
            }
        }
        return true;
    }

    const auto reserved = runtime_->tracks[runtime_->last_track].track.missing_value;
    uint32_t begin = first_valid + 1;
    for (uint32_t i = begin; i < span.sample_count; ++i) {
        const auto raw = edf_read_i16_le_sample(span.data, i);
        if (missing_minus_one && raw == -1) {
            if (begin < i && !accept_raw_run(session_index, series, span, begin, i)) return false;
            begin = i + 1;
        } else if (raw == reserved) {
            failure_reason_ = "report_signal_store_value_invalid";
            return false;
        }
    }
    return begin == span.sample_count ||
        accept_raw_run(session_index, series, span, begin, span.sample_count);
}


bool ReportSignalStoreBuilder::flush_blocks(bool include_partial,
                                             bool *progressed,
                                             bool final_flush) {
    if (!runtime_ || failure_reason_) return false;
    if (!store_) {
        failure_reason_ = "report_signal_store_writer_unavailable";
        return false;
    }

    const bool in_progress = runtime_->merge_pending || runtime_->writing_track != SIZE_MAX;
    if (!include_partial && !runtime_->completed_blocks_pending && !in_progress) return true;

    if (in_progress) {
        if (store_->poll() && progressed) *progressed = true;
        if (!store_->status().terminal()) return false;
        if (store_->status().state != ReportSignalStoreState::Ready) {
            // The service retains the error until the engine resets it.
            failure_reason_ = store_->status().error;
            return false;
        }

        store_->reset();
        runtime_->merge_pending = false;
    }

    if (runtime_->writing_track != SIZE_MAX) {
        TrackWork &work = runtime_->tracks[runtime_->writing_track];

        for (size_t i = 0; i < runtime_->writing_count; ++i) {
            const size_t slot = runtime_->writing_slot + i;
            if (!final_flush && !runtime_->flushing_partial && !work.spare_block) {
                work.spare_block = std::move(work.blocks[slot]);
            } else {
                runtime_->buffered_bytes -= work.blocks[slot]->size();
                work.blocks[slot].reset();
            }
            work.written_blocks[slot / 8] |=
                static_cast<uint8_t>(1u << (slot % 8));
        }
        work.file_exists = true;
        work.flushed_through = static_cast<int>(runtime_->writing_slot + runtime_->writing_count - 1);
        runtime_->writing_track = SIZE_MAX;
        runtime_->writing_slot = 0;
        runtime_->writing_count = 0;
    }

    using Update = ReportSignalStoreService::BlockUpdate;
    const auto lane = runtime_->request.priority == ReportRequestPriority::Foreground
        ? StorageAtomicWriteLane::Foreground : StorageAtomicWriteLane::Maintenance;

    // New blocks can drain while a published quarter waits for its last
    // channel. At the end, a missing replay means we lost a whole quarter.
    const bool waiting = runtime_->awaiting_replay(final_flush);
    if (waiting && final_flush) {
        failure_reason_ = "report_source_changed_incomplete";
        return false;
    }

    // The executor cannot add samples until this flush finishes. Merge all
    // published blocks in place before marking or overwriting any of them.
    while (!waiting && runtime_->merge_track < runtime_->track_count) {
        auto &work = runtime_->tracks[runtime_->merge_track];
        while (work.publication && runtime_->merge_slot < work.publication->published.block_slot_count) {
            const size_t slot = runtime_->merge_slot;
            if (!work.ready_to_flush(slot, include_partial, final_flush) ||
                !work.publication->published.block_present(slot)) {
                ++runtime_->merge_slot;
                continue;
            }

            const auto admitted = store_->start_block(
                work.track, slot, work.blocks[slot], Update::MergeOnly,
                work.file_exists, runtime_->request.ticket.generation,
                lane, include_partial, work.publication.get(),
                work.changes(slot, runtime_->plan->continuous_append()));

            if (admitted == OperationAdmission::Busy) return false;
            if (admitted != OperationAdmission::Accepted) {
                failure_reason_ = "report_signal_store_block_merge_rejected";
                return false;
            }

            runtime_->merge_pending = true;
            ++runtime_->merge_slot;
            if (progressed) *progressed = true;
            return false;
        }
        ++runtime_->merge_track;
        runtime_->merge_slot = 0;
    }

    for (size_t i = 0; i < runtime_->track_count; ++i) {
        TrackWork &work = runtime_->tracks[i];
        for (size_t slot = 0; slot < runtime_->block_slot_count; ++slot) {
            if (!work.ready_to_flush(slot, include_partial, final_flush)) continue;

            const bool existing_block =
                (work.written_blocks[slot / 8] & (1u << (slot % 8))) != 0;

            // While encoding 10 s envelopes the writer still holds the packed
            // 1 s plane and the builder retains every quarter and its bitmap.
            constexpr size_t edf_batch_block_bytes = ReportEdfQuarter::Bytes +
                ReportEdfQuarter::SecondsBytes + ReportEdfQuarter::SecondsBytes / 10;

            const size_t bytes_per_block = work.track.storage == ReportSampleStorage::Edf
                ? Memory::buffer_budget(edf_batch_block_bytes, ReportEdfQuarter::SecondsBytes)
                : (REPORT_SIGNAL_STORE_BLOCK_MS / work.track.sample_interval_ms) * sizeof(int16_t);
            const size_t batch_bytes = Memory::buffer_budget(
                AC_STORAGE_RANGE_WRITE_MAX_BYTES, 64 * 1024);

            const size_t batch_limit = std::max<size_t>(1, std::min(
                ReportSignalStoreService::MaxWriteBatchBlocks,
                (batch_bytes - ReportSignalStoreFileCodec::HeaderBytes) / bytes_per_block));

            size_t block_count = 1;
            if (!existing_block) {
                for (; block_count < batch_limit; ++block_count) {
                    const size_t candidate = slot + block_count;
                    if (candidate >= runtime_->block_slot_count ||
                        !work.ready_to_flush(candidate, include_partial, final_flush) ||
                        (work.written_blocks[candidate / 8] &
                         (1u << (candidate % 8)))) {
                        break;
                    }
                }

                if (!include_partial && block_count < batch_limit &&
                    slot + block_count >= static_cast<size_t>(work.newest_slot)) {
                    // Batch by bytes: slow signals need not close a file
                    // after only a few kilobytes. Gaps still end a batch.
                    continue;
                }
            }

            OperationAdmission admitted = OperationAdmission::Rejected;
            if (existing_block) {
                const bool merged = work.publication && work.publication->published.block_present(slot);
                if (merged) {
                    if (waiting) continue;
                    runtime_->group_rewrites(i, slot, include_partial, final_flush);
                }

                admitted = store_->start_block(
                    work.track, slot, work.blocks[slot],
                    merged ? Update::WriteMerged : Update::MergeAndWrite,
                    work.file_exists, runtime_->request.ticket.generation,
                    lane, include_partial, work.publication.get(),
                    work.changes(slot, runtime_->plan->continuous_append()));
            } else {
                admitted = store_->start_blocks(
                    work.track, slot, work.blocks + slot, block_count,
                    work.file_exists, runtime_->request.ticket.generation,
                    lane, include_partial, work.publication.get());
            }

            if (admitted == OperationAdmission::Busy) return false;
            if (admitted != OperationAdmission::Accepted) {
                failure_reason_ = "report_signal_store_block_write_rejected";
                return false;
            }

            if (progressed) *progressed = true;
            runtime_->writing_track = i;
            runtime_->writing_slot = slot;
            runtime_->writing_count = block_count;
            return false;
        }
    }

    runtime_->merge_track = 0;
    runtime_->completed_blocks_pending = false;
    return true;
}

bool ReportSignalStoreBuilder::ready(bool *progressed) {
    if (progressed) *progressed = false;
    if (!runtime_) return false;

    // Finish draining a pressure-triggered batch before accepting more input.
    // Otherwise freeing the first track drops below the threshold, leaving
    // other tracks pinned while that same first track is rewritten repeatedly.
    runtime_->trim_spares();
    runtime_->flushing_partial |= runtime_->buffered_bytes > block_buffer_budget();

    if (!flush_blocks(runtime_->flushing_partial, progressed)) return false;

    runtime_->flushing_partial = false;
    return true;
}

bool ReportSignalStoreBuilder::end_operation(bool *progressed) {
    return ready(progressed);
}

bool ReportSignalStoreBuilder::end_record() {
    const auto &inspiration = runtime_->inspiration_spans;
    const auto &ratios = runtime_->ie_spans;
    size_t ti_span = 0;
    size_t ie_span = 0;
    size_t t = 0;
    size_t e = 0;
    while (ti_span < inspiration.size() && ie_span < ratios.size()) {
        const auto &ti = inspiration[ti_span].samples;
        const auto &ie = ratios[ie_span].samples;
        if (t == ti.sample_count) {
            ++ti_span;
            t = 0;
            continue;
        }
        if (e == ie.sample_count) {
            ++ie_span;
            e = 0;
            continue;
        }

        const int64_t timestamp = ti.timestamp_at(t);
        const int64_t other_timestamp = ie.timestamp_at(e);
        if (timestamp < other_timestamp) { ++t; continue; }
        if (timestamp > other_timestamp) { ++e; continue; }

        if (!ti.missing_at(t) && !ie.missing_at(e)) {
            const int32_t inspiration_ms = ti.value_milli_at(t);
            const int32_t ratio = ie.value_milli_at(e);
            if (inspiration_ms > 0 && ratio > 0) {
                // I:E is percent: 100 means Ti == Te. Both inputs are milli-units.
                const int64_t expiration =
                    (static_cast<int64_t>(inspiration_ms) * 100000 + ratio / 2) / ratio;
                if (expiration <= INT32_MAX) {
                    const auto &part = inspiration[ti_span];
                    const auto &track = runtime_->tracks[part.track].track;
                    const auto *session = runtime_->plan->session(part.session);
                    const uint32_t duration = static_cast<uint32_t>(std::min<int64_t>(
                        track.sample_interval_ms, session->output_window.end_ms - timestamp));

                    if (!runtime_->session_statistics.accept(part.session, duration,
                            ReportSignalId::InspiratoryDuration, expiration, true,
                            timestamp < runtime_->closed_before_ms)) {
                        failure_reason_ = "report_session_statistics_allocation_failed";
                        return false;
                    }

                    if (timestamp < runtime_->closed_before_ms) {
                        if (!runtime_->closed_metrics.accept_expiration_time(expiration)) {
                            failure_reason_ = "report_signal_store_metrics_allocation_failed";
                            return false;
                        }
                    } else {
                        TrackWork &work = runtime_->tracks[inspiration[ti_span].track];
                        if (!runtime_->prepare_tail(work)) {
                            failure_reason_ = "report_signal_store_tail_allocation_failed";
                            return false;
                        }
                        if (!work.tail_metrics->accept_expiration_time(expiration)) {
                            failure_reason_ = "report_signal_store_metrics_allocation_failed";
                            return false;
                        }
                    }
                }
            }
        }
        ++t;
        ++e;
    }

    runtime_->inspiration_spans.clear();
    runtime_->ie_spans.clear();
    return true;
}

bool ReportSignalStoreBuilder::accept_event(
    uint16_t session_index,
    const ReportEventRecord &event) {
    if (!runtime_ || !runtime_->active || !runtime_->plan) {
        failure_reason_ = "report_signal_store_event_context_invalid";
        return false;
    }

    const ReportReadSession *session = runtime_->plan->session(session_index);
    if (!session || event.code == 0 || event.duration_ms < 0 ||
        !report_event_overlaps_window(
            event,
            session->output_window.start_ms,
            session->output_window.end_ms) ||
        event.start_ms < runtime_->first_block_start_ms ||
        event.start_ms >= runtime_->first_block_start_ms +
            static_cast<int64_t>(runtime_->block_slot_count) *
                REPORT_SIGNAL_STORE_BLOCK_MS) {
        failure_reason_ = "report_signal_store_event_invalid";
        return false;
    }

    if (!runtime_->reserve_events(runtime_->event_count + 1)) {
        failure_reason_ = "report_signal_store_event_allocation_failed";
        return false;
    }
    runtime_->events[runtime_->event_count++] = event;
    return true;
}

bool ReportSignalStoreBuilder::finish_build(bool *progressed) {
    if (!runtime_ || !runtime_->active || !runtime_->plan) {
        failure_reason_ = "report_signal_store_finish_state_invalid";
        return false;
    }

    if (progressed) *progressed = false;

    if (!flush_blocks(true, progressed, true)) return false;

    if (runtime_->event_count > 1) {
        std::sort(runtime_->events,
                  runtime_->events + runtime_->event_count,
                  report_event_record_less);
    }
    size_t unique_events = 0;
    for (size_t i = 0; i < runtime_->event_count; ++i) {
        if (unique_events > 0 &&
            report_event_record_equal(runtime_->events[unique_events - 1],
                                      runtime_->events[i])) {
            continue;
        }
        runtime_->events[unique_events++] = runtime_->events[i];
    }
    runtime_->event_count = unique_events;

    ReportEventCounts event_counts;
    uint64_t csr_duration_ms = 0;
    for (size_t i = 0; i < runtime_->event_count; ++i) {
        const ReportEventRecord &event = runtime_->events[i];
        report_night_count_event(event_counts, event);
        add_csr_duration(event, csr_duration_ms);
    }

    void *bundle_storage = Memory::alloc_large(
        sizeof(ReportSignalStoreBundle), false);
    if (!bundle_storage) {
        failure_reason_ = "report_signal_store_bundle_allocation_failed";
        return false;
    }
    ReportSignalStoreBundle *raw_bundle =
        new (bundle_storage) ReportSignalStoreBundle();
    std::shared_ptr<ReportSignalStoreBundle> bundle(
        raw_bundle, destroy_bundle);
    if (runtime_->track_count > 0 &&
        !bundle->allocate_signals(runtime_->track_count)) {
        failure_reason_ = "report_signal_store_files_allocation_failed";
        return false;
    }

    bundle->sleep_day = runtime_->plan->night().sleep_day;
    bundle->source_revision = runtime_->plan->night().source_revision;
    bundle->generation = runtime_->store_generation;
    bundle->checkpoint_slot = runtime_->checkpoint_slot;

    const auto &previous_checkpoint = runtime_->previous_checkpoint.view;

    for (size_t i = 0; i < runtime_->track_count; ++i) {
        TrackWork &work = runtime_->tracks[i];
        if (!work.source_present && i < previous_checkpoint.track_count) {
            if (!runtime_->prepare_tail(work) ||
                (work.closed.tail_metrics_size && !work.tail_metrics->restore(
                    work.closed.tail_metrics, work.closed.tail_metrics_size))) {
                failure_reason_ = "report_signal_store_retained_tail_invalid";
                return false;
            }

            work.track.valid_sample_count = work.previous_full.valid_sample_count;
            work.track.first_valid_sample_ms = work.previous_full.first_valid_sample_ms;
            work.track.last_valid_sample_ms = work.previous_full.last_valid_sample_ms;
            if (runtime_->closed_before_ms > previous_checkpoint.closed_before_ms) {
                if (!runtime_->closed_metrics.merge(*work.tail_metrics)) {
                    failure_reason_ = "report_signal_store_metrics_merge_failed";
                    return false;
                }
                work.closed = work.previous_full;
                work.tail_metrics->clear();
            }
        }
    }

    for (size_t i = 0; i < runtime_->track_count; ++i) {
        TrackWork &work = runtime_->tracks[i];
        ReportSignalStoreFilePayload &payload = bundle->signals_[i];
        payload.track = work.track;
        runtime_->release_track_blocks(work);
    }

    // Preserve the closed contribution before folding in replaceable tails.
    const auto metrics = runtime_->closed_metrics.snapshot();
    if (!metrics) {
        failure_reason_ = "report_signal_store_checkpoint_allocation_failed";
        return false;
    }

    for (size_t i = 0; i < runtime_->track_count; ++i) {
        const TrackWork &work = runtime_->tracks[i];
        if (work.tail_metrics &&
            !runtime_->closed_metrics.merge(*work.tail_metrics)) {
            failure_reason_ = "report_signal_store_metrics_merge_failed";
            return false;
        }
    }

    ReportSignalStoreEventFileData event_data;
    event_data.sleep_day = bundle->sleep_day;
    event_data.source_revision = bundle->source_revision;
    event_data.generation = bundle->generation;
    event_data.first_block_start_ms = runtime_->first_block_start_ms;
    event_data.block_slot_count = runtime_->block_slot_count;
    event_data.events = runtime_->events;
    event_data.event_count = runtime_->event_count;
    const auto events = ReportSignalStoreEventCodec::encode(event_data);
    if (!events) {
        failure_reason_ = "report_signal_store_events_encode_failed";
        return false;
    }

    uint64_t duration_ms = 0;
    for (size_t i = 0; i < runtime_->plan->session_count(); ++i) {
        const ReportReadSession *session = runtime_->plan->session(i);
        const uint64_t span = static_cast<uint64_t>(
            session->output_window.end_ms - session->output_window.start_ms);
        if (duration_ms > UINT64_MAX - span) {
            failure_reason_ = "report_signal_store_duration_overflow";
            return false;
        }
        duration_ms += span;
    }

    ReportSignalStoreNight night;
    night.sleep_day = bundle->sleep_day;
    night.source_revision = bundle->source_revision;
    night.day_start_ms = runtime_->plan->night().day_start_ms;
    night.day_end_ms = runtime_->plan->night().day_end_ms;
    night.closed_therapy_duration_ms = duration_ms;
    night.generation = bundle->generation;
    night.fixed_signal_headers = runtime_->fixed_signal_headers;

    night.compression_version = REPORT_SIGNAL_STORE_PLANES_ONLY;

    night.timezone_offset_minutes =
        runtime_->plan->night().timezone_offset_valid
            ? runtime_->plan->night().timezone_offset_minutes : 0;
    night.available_event_mask =
        runtime_->plan->requested_event_mask() &
        ~runtime_->plan->missing_event_mask();
    night.source_flags = runtime_->plan->night().source_flags;
    night.checkpoint_slot = bundle->checkpoint_slot;
    night.event_count = static_cast<uint32_t>(runtime_->event_count);
    night.requested_signal_mask = runtime_->plan->requested_signal_mask();
    night.missing_required_signal_mask =
        runtime_->plan->missing_required_signal_mask();
    night.missing_optional_signal_mask =
        runtime_->plan->missing_optional_signal_mask();
    night.requested_event_mask = runtime_->plan->requested_event_mask();
    night.missing_event_mask = runtime_->plan->missing_event_mask();
    night.events = event_counts;
    night.statistics = runtime_->closed_metrics.finish();
    apply_daily_summary(night, runtime_->plan->night(), csr_duration_ms);
    night.session_count = runtime_->plan->session_count();
    night.track_count = runtime_->track_count;

    bundle->session_statistics = runtime_->session_statistics.finish(
        night, runtime_->closed_before_ms);
    if (!bundle->session_statistics) {
        failure_reason_ = "report_session_statistics_allocation_failed";
        return false;
    }

    // ReportReadSession is not a flat NightCatalogTimeRange array.
    NightCatalogTimeRange *sessions = nullptr;
    if (night.session_count > 0) {
        sessions = static_cast<NightCatalogTimeRange *>(Memory::alloc_large(
            night.session_count * sizeof(NightCatalogTimeRange), false));
        if (!sessions) {
            failure_reason_ = "report_signal_store_sessions_allocation_failed";
            return false;
        }
        for (size_t i = 0; i < night.session_count; ++i) {
            sessions[i] = runtime_->plan->session(i)->output_window;
        }
        night.sessions = sessions;
    }

    ReportSignalStoreTrack *tracks = nullptr;
    if (night.track_count > 0) {
        tracks = static_cast<ReportSignalStoreTrack *>(Memory::alloc_large(
            night.track_count * sizeof(ReportSignalStoreTrack), false));
        if (!tracks) {
            Memory::free(sessions);
            failure_reason_ = "report_signal_store_index_allocation_failed";
            return false;
        }
        for (size_t i = 0; i < night.track_count; ++i) {
            tracks[i] = bundle->signals_[i].track;
        }
        night.tracks = tracks;
    }

    auto metadata = ReportSignalStoreNightCodec::prepare(
        night, &bundle->metadata_view);
    Memory::free(tracks);
    Memory::free(sessions);

    if (!metadata) {
        failure_reason_ = "report_signal_store_metadata_encode_failed";
        return false;
    }

    // Transfer borrowed page indexes to the metadata owner before retiring
    // the per-track work buffers.
    for (size_t i = 0; i < bundle->signal_count(); ++i) {
        auto &track = bundle->signals_[i].track;
        if (track.presence) bundle->metadata_view.track(i, track);
    }

    bundle->histogram = ReportNightHistogramCodec::encode(
        runtime_->closed_metrics, bundle->metadata_view);
    if (!bundle->histogram) {
        failure_reason_ = "report_night_histogram_allocation_failed";
        return false;
    }
    runtime_->closed_metrics.clear();

    const auto progress = ReportPlanner::capture_progress(
        *runtime_->plan, runtime_->closed_before_ms);
    LargeScratchArray<ReportBuildTrackState> closed_tracks;
    LargeScratchArray<std::shared_ptr<const LargeByteBuffer>> tail_snapshots;
    if (!progress ||
        !closed_tracks.allocate(runtime_->track_count) ||
        !tail_snapshots.allocate(runtime_->track_count)) {
        failure_reason_ = "report_signal_store_checkpoint_allocation_failed";
        return false;
    }

    for (size_t i = 0; i < runtime_->track_count; ++i) {
        TrackWork &work = runtime_->tracks[i];
        auto &closed = *closed_tracks.append();
        closed = work.closed;
        closed.tail_metrics = nullptr;
        closed.tail_metrics_size = 0;
        if (work.tail_metrics) {
            auto &snapshot = *tail_snapshots.append();
            snapshot = work.tail_metrics->snapshot();
            if (!snapshot) {
                failure_reason_ = "report_signal_store_tail_snapshot_failed";
                return false;
            }
            closed.tail_metrics = snapshot->data();
            closed.tail_metrics_size = snapshot->size();
            work.tail_metrics->clear();
        }
    }

    ReportBuildCheckpoint checkpoint;
    checkpoint.sleep_day = bundle->sleep_day;
    checkpoint.source_revision = bundle->source_revision;
    checkpoint.generation = bundle->generation;
    checkpoint.closed_before_ms = runtime_->closed_before_ms;
    checkpoint.tracks = closed_tracks.data();
    checkpoint.track_count = closed_tracks.size();
    checkpoint.progress = progress->data();
    checkpoint.progress_size = progress->size();
    checkpoint.metrics = metrics->data();
    checkpoint.metrics_size = metrics->size();
    checkpoint.events = events->data();
    checkpoint.events_size = events->size();

    if (runtime_->plan->continuous_append()) {
        try {
            auto changes = std::allocate_shared<ReportPlotChanges>(
                LargeAllocator<ReportPlotChanges>(), runtime_->track_count);

            for (size_t i = 0; i < changes->size(); ++i) {
                (*changes)[i] = runtime_->tracks[i].changed_samples;
            }
            bundle->plot_changes = std::move(changes);
        } catch (const std::bad_alloc &) {
            // The browser can reload the plots without this hint.
        }
    }

    // The checkpoint now refers only to owned snapshots and event bytes.
    runtime_->clear_work();

    bundle->checkpoint = ReportBuildCheckpointCodec::encode(
        checkpoint, &failure_reason_);

    if (!bundle->checkpoint) {
        return false;
    }

    bundle->metadata = ReportSignalStoreNightCodec::finish(
        std::move(metadata), bundle->metadata_view, *bundle->checkpoint);

    runtime_->completed = std::move(bundle);
    failure_reason_ = nullptr;
    return true;
}

void ReportSignalStoreBuilder::discard_build() {
    if (!runtime_) return;
    if (store_) store_->cancel();
    runtime_->clear_work();
    runtime_->completed.reset();
}

std::shared_ptr<ReportSignalStoreBundle>
ReportSignalStoreBuilder::take_completed() {
    if (!runtime_) return {};
    return std::move(runtime_->completed);
}

}  // namespace aircannect
