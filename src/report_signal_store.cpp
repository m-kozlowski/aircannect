#include "report_signal_store.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "little_endian.h"
#include "memory_manager.h"
#include "report_build_checkpoint.h"
#include "storage_path.h"
#include "storage_scan_port.h"

namespace aircannect {
namespace {

bool signal_valid(ReportSignalId signal) {
    return report_signal_bit(signal) != 0;
}

bool bitmap_bit(const uint8_t *bitmap, size_t index) {
    return (bitmap[index / 8] & (1u << (index % 8))) != 0;
}

bool format_cadence(uint32_t interval_ms, char *out, size_t out_size) {
    if (!out || out_size == 0 || interval_ms == 0) return false;

    constexpr uint32_t MILLIOHZ_PER_HZ = 1000;
    constexpr uint32_t MILLIOHZ_PER_SECOND = 1000 * MILLIOHZ_PER_HZ;
    if ((MILLIOHZ_PER_SECOND % interval_ms) != 0) {
        const int written = snprintf(out, out_size, "%ums", interval_ms);
        return written > 0 && static_cast<size_t>(written) < out_size;
    }

    const uint32_t millihz = MILLIOHZ_PER_SECOND / interval_ms;
    const uint32_t whole = millihz / MILLIOHZ_PER_HZ;
    uint32_t fraction = millihz % MILLIOHZ_PER_HZ;
    if (fraction == 0) {
        const int written = snprintf(out, out_size, "%uhz", whole);
        return written > 0 && static_cast<size_t>(written) < out_size;
    }

    while ((fraction % 10) == 0) fraction /= 10;
    const int written = snprintf(out,
                                 out_size,
                                 "%up%uhz",
                                 whole,
                                 fraction);
    return written > 0 && static_cast<size_t>(written) < out_size;
}

const char *encoding_suffix(ReportSignalStoreEncoding encoding) {
    switch (encoding) {
        case ReportSignalStoreEncoding::Signed16: return "s16";
    }
    return nullptr;
}

float fallback_scale(ReportSignalId signal) {
    switch (signal) {
        case ReportSignalId::Flow:
        case ReportSignalId::Leak: return 0.1f;
        case ReportSignalId::IeRatio: return 1.0f;
        case ReportSignalId::TidalVolume:
        case ReportSignalId::FlowLimitation:
        case ReportSignalId::InspiratoryDuration:
        case ReportSignalId::Snore: return 0.001f;
        default: return 0.01f;
    }
}

}  // namespace

ReportSignalStoreTrack ReportSignalStoreTrack::format_for(
    const ReportSeriesDescriptor &series,
    const EdfSignalScale *scale,
    int64_t timestamp_ms) {
    ReportSignalStoreTrack track;
    const float multiplier = report_series_unit_multiplier(series);
    track.signal = series.signal;
    track.sample_interval_ms = series.sample_interval_ms;
    track.grid_phase_ms = report_grid_phase(timestamp_ms, series.sample_interval_ms);
    track.value_scale = scale ? scale->scale * multiplier
                              : fallback_scale(series.signal);
    track.value_offset = scale ? scale->offset * multiplier : 0.0f;
    track.missing_value = scale && scale->digital_min == INT16_MIN
        ? INT16_MAX : INT16_MIN;
    return track;
}

bool ReportSignalStoreTrack::same_format(const ReportSignalStoreTrack &other) const {
    return signal == other.signal &&
        sample_interval_ms == other.sample_interval_ms &&
        grid_phase_ms == other.grid_phase_ms &&
        value_scale == other.value_scale && value_offset == other.value_offset &&
        missing_value == other.missing_value;
}

bool ReportSignalStoreFilePayload::valid() const {
    return report_signal_store_track_valid(track);
}

ReportSignalStoreBundle::~ReportSignalStoreBundle() {
    for (size_t i = 0; i < signal_count_; ++i) {
        signals_[i].~ReportSignalStoreFilePayload();
    }
    Memory::free(signals_);
}

const ReportSignalStoreFilePayload *ReportSignalStoreBundle::signal(
    size_t index) const {
    return index < signal_count_ ? &signals_[index] : nullptr;
}

bool ReportSignalStoreBundle::allocate_signals(size_t count) {
    if (signals_ || signal_count_ != 0 || count == 0 ||
        count > SIZE_MAX / sizeof(ReportSignalStoreFilePayload)) {
        return false;
    }

    signals_ = static_cast<ReportSignalStoreFilePayload *>(
        Memory::alloc_large(
            count * sizeof(ReportSignalStoreFilePayload), false));
    if (!signals_) return false;

    for (size_t i = 0; i < count; ++i) {
        new (&signals_[i]) ReportSignalStoreFilePayload();
    }
    signal_count_ = count;
    return true;
}

bool ReportSignalStoreBundle::valid() const {
    if (!sleep_day.valid() || !source_revision.valid() || generation == 0 ||
        !metadata || !checkpoint || !checkpoint_slot || (signal_count_ > 0 && !signals_)) {
        return false;
    }

    ReportSignalStoreNightView night;
    if (!ReportSignalStoreNightCodec::decode(
            metadata->data(), metadata->size(), night) ||
        night.night.sleep_day != sleep_day ||
        night.night.source_revision != source_revision ||
        night.night.generation != generation ||
        night.night.track_count != signal_count_ ||
        night.night.checkpoint_slot != checkpoint_slot ||
        night.night.checkpoint_size != checkpoint->size()) {
        return false;
    }

    ReportBuildCheckpointView state;
    if (!ReportBuildCheckpointCodec::decode(checkpoint->data(), checkpoint->size(), state) ||
        !state.matches(night.night)) return false;

    ReportSignalStoreEventFileView event_view;
    if (!ReportSignalStoreEventCodec::inspect(
            state.events, state.events_size, event_view) ||
        event_view.sleep_day != sleep_day ||
        event_view.source_revision != night.night.data_revision() ||
        event_view.generation != generation ||
        event_view.event_count != night.night.event_count) {
        return false;
    }

    for (size_t i = 0; i < signal_count_; ++i) {
        ReportSignalStoreTrack indexed;
        if (!signals_[i].valid() || !night.track(i, indexed) ||
            indexed.signal != signals_[i].track.signal ||
            indexed.sample_interval_ms !=
                signals_[i].track.sample_interval_ms ||
            indexed.grid_phase_ms != signals_[i].track.grid_phase_ms ||
            indexed.sleep_day != signals_[i].track.sleep_day ||
            indexed.source_revision != signals_[i].track.source_revision ||
            indexed.generation != signals_[i].track.generation ||
            indexed.fixed_header != signals_[i].track.fixed_header ||
            indexed.value_scale != signals_[i].track.value_scale ||
            indexed.value_offset != signals_[i].track.value_offset ||
            indexed.missing_value != signals_[i].track.missing_value ||
            indexed.track_index != signals_[i].track.track_index) {
            return false;
        }
    }
    return true;
}

bool report_signal_store_track_valid(
    const ReportSignalStoreTrack &track) {
    if (!track.sleep_day.valid() || !track.source_revision.valid() ||
        !signal_valid(track.signal) || track.generation == 0 ||
        track.encoding != ReportSignalStoreEncoding::Signed16 ||
        track.unit != report_signal_store_unit(track.signal) ||
        !isfinite(track.value_scale) || track.value_scale == 0.0f ||
        !isfinite(track.value_offset) ||
        track.sample_interval_ms < 40 ||
        (REPORT_SIGNAL_STORE_BLOCK_MS % track.sample_interval_ms) != 0 ||
        track.grid_phase_ms >= track.sample_interval_ms ||
        track.first_block_start_ms <= 0 ||
        track.first_block_start_ms > INT64_MAX -
            static_cast<int64_t>(REPORT_SIGNAL_STORE_MAX_BLOCKS) *
                REPORT_SIGNAL_STORE_BLOCK_MS ||
        (track.first_block_start_ms % REPORT_SIGNAL_STORE_BLOCK_MS) != 0 ||
        track.block_slot_count == 0 ||
        track.block_slot_count > REPORT_SIGNAL_STORE_MAX_BLOCKS ||
        track.present_block_count == 0 ||
        track.present_block_count > track.block_slot_count ||
        (track.lod_mask & ~(REPORT_SIGNAL_STORE_LOD_1S |
                            REPORT_SIGNAL_STORE_LOD_10S)) != 0 ||
        track.first_valid_sample_ms < track.first_block_start_ms ||
        track.last_valid_sample_ms < track.first_valid_sample_ms ||
        track.valid_sample_count == 0 ||
        track.expected_sample_count < track.valid_sample_count) {
        return false;
    }
    if ((track.lod_mask & REPORT_SIGNAL_STORE_LOD_1S) != 0 &&
        track.sample_interval_ms >= 1000) {
        return false;
    }
    if ((track.lod_mask & REPORT_SIGNAL_STORE_LOD_10S) != 0 &&
        track.sample_interval_ms >= REPORT_SIGNAL_STORE_LOD_10S_MS) {
        return false;
    }

    size_t present = 0;
    for (size_t i = 0; i < track.block_slot_count; ++i) {
        if (bitmap_bit(track.present_blocks, i)) ++present;
    }

    for (size_t i = track.block_slot_count;
         i < REPORT_SIGNAL_STORE_MAX_BLOCKS;
         ++i) {
        if (bitmap_bit(track.present_blocks, i)) return false;
    }

    return present == track.present_block_count;
}

// Accept only a direct generation directory from the storage inventory.
bool report_signal_store_generation_directory(const StorageScanEntryView &entry,
                                              const char *base, uint32_t &generation) {
    if (!entry.directory || !entry.path) return false;
    const size_t length = strlen(base);
    if (strncmp(entry.path, base, length) != 0 ||
        entry.path[length] != '/') return false;
    const char *name = entry.path + length + 1;
    if (strlen(name) != 9 || name[0] != 'g') return false;

    generation = 0;
    for (size_t i = 1; i < 9; ++i) {
        const char c = name[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
        generation = (generation << 4) | (c <= '9' ? c - '0' : c - 'a' + 10);
    }
    return generation != 0;
}

bool report_signal_store_night_path(SleepDayId sleep_day,
                                    char *out,
                                    size_t out_size,
                                    bool retained_history) {
    char directory[AC_STORAGE_PATH_MAX] = {};
    if (!out || !report_signal_store_night_directory(
            sleep_day, directory, sizeof(directory))) {
        return false;
    }

    const int written = snprintf(out,
                                 out_size,
                                 "%s/%s",
                                 directory,
                                 retained_history
                                     ? "clock-conflict.meta"
                                     : "night.meta");
    return written > 0 && static_cast<size_t>(written) < out_size;
}

bool report_signal_store_night_directory(SleepDayId sleep_day,
                                         char *out,
                                         size_t out_size) {
    char day[9] = {};
    if (!out || !sleep_day.format_yyyymmdd(day, sizeof(day))) return false;

    const int written = snprintf(out,
                                 out_size,
                                 "%s/%.4s/%.2s/%.2s",
                                 REPORT_SIGNAL_STORE_ROOT,
                                 day,
                                 day + 4,
                                 day + 6);
    return written > 0 && static_cast<size_t>(written) < out_size;
}

bool report_signal_store_generation_path(SleepDayId sleep_day,
                                         uint32_t generation,
                                         char *out,
                                         size_t out_size) {
    char directory[AC_STORAGE_PATH_MAX] = {};
    if (!out || generation == 0 || !report_signal_store_night_directory(
            sleep_day, directory, sizeof(directory))) {
        return false;
    }

    const int written = snprintf(out,
                                 out_size,
                                 "%s/g%08x",
                                 directory,
                                 static_cast<unsigned>(generation));
    return written > 0 && static_cast<size_t>(written) < out_size;
}

uint16_t ReportSignalStoreTrack::presence_page(size_t slot) const {
    if (!presence || slot >= block_slot_count) return 0;
    return LittleEndian::get_le16(presence + slot * 2) & ~ReportSamplePresence::Rewriting;
}

bool ReportSignalStoreTrack::rewriting(size_t slot) const {
    return presence && slot < block_slot_count &&
        (LittleEndian::get_le16(presence + slot * 2) & ReportSamplePresence::Rewriting);
}

NightCatalogTimeRange ReportSignalStoreTrack::block_write_window(
    size_t slot, const NightCatalogTimeRange *changed_samples) const {
    const NightCatalogTimeRange full{0, REPORT_SIGNAL_STORE_BLOCK_MS};
    if (!changed_samples || !fixed_header) return full;

    const int64_t start = first_block_start_ms +
        static_cast<int64_t>(slot) * REPORT_SIGNAL_STORE_BLOCK_MS;
    return night_catalog_intersection(full,
        {changed_samples->start_ms - start, changed_samples->end_ms - start});
}

static bool signal_path(const ReportSignalStoreTrack &track, const char *plane,
                        const char *suffix, char *out, size_t out_size) {
    char generation_path[AC_STORAGE_PATH_MAX] = {};
    char cadence[24] = {};
    const char *name = report_signal_store_name(track.signal);
    if (!out || !name || !name[0] || !suffix ||
        !report_signal_store_generation_path(
            track.sleep_day, track.generation,
            generation_path, sizeof(generation_path)) ||
        !format_cadence(track.sample_interval_ms,
                        cadence,
                        sizeof(cadence))) {
        return false;
    }

    const int written = track.track_index == 0
        ? snprintf(out,
                   out_size,
                   "%s/signals/%s.%s.%s.%s",
                   generation_path,
                   name,
                   cadence,
                   plane,
                   suffix)
        : snprintf(out,
                   out_size,
                   "%s/signals/%s.%s.%u.%s.%s",
                   generation_path,
                   name,
                   cadence,
                   track.track_index,
                   plane,
                   suffix);
    return written > 0 && static_cast<size_t>(written) < out_size;
}

bool report_signal_store_signal_path(const ReportSignalStoreTrack &track,
                                     ReportSignalStoreLevel level,
                                     char *out, size_t out_size) {
    const char *plane = nullptr;
    switch (level) {
        case ReportSignalStoreLevel::Raw:
            plane = "raw";
            break;
        case ReportSignalStoreLevel::OneSecond:
            plane = track.lod_bank ? "1s.alt.minmax" : "1s.minmax";
            break;
        case ReportSignalStoreLevel::TenSeconds:
            plane = track.lod_bank ? "10s.alt.minmax" : "10s.minmax";
            break;
        default: return false;
    }

    return signal_path(track, plane, encoding_suffix(track.encoding), out, out_size);
}

bool report_signal_store_presence_path(const ReportSignalStoreTrack &track,
                                       char *out, size_t out_size) {
    return signal_path(track, "presence", "bin", out, out_size);
}

bool report_signal_store_events_path(SleepDayId sleep_day,
                                     uint32_t generation,
                                     char *out,
                                     size_t out_size) {
    char generation_path[AC_STORAGE_PATH_MAX] = {};
    if (!out || !report_signal_store_generation_path(
            sleep_day, generation, generation_path, sizeof(generation_path))) {
        return false;
    }

    const int written = snprintf(out,
                                 out_size,
                                 "%s/events.evt",
                                 generation_path);
    return written > 0 && static_cast<size_t>(written) < out_size;
}

ReportSignalStoreUnit report_signal_store_unit(ReportSignalId signal) {
    switch (signal) {
        case ReportSignalId::Flow:
        case ReportSignalId::Leak:
        case ReportSignalId::MinuteVentilation:
        case ReportSignalId::TargetMinuteVentilation:
            return ReportSignalStoreUnit::LitresPerMinute;
        case ReportSignalId::InspiratoryPressure:
        case ReportSignalId::ExpiratoryPressure:
        case ReportSignalId::MaskPressure:
            return ReportSignalStoreUnit::CentimetresWater;
        case ReportSignalId::InspiratoryDuration:
            return ReportSignalStoreUnit::Seconds;
        case ReportSignalId::RespiratoryRate:
            return ReportSignalStoreUnit::BreathsPerMinute;
        case ReportSignalId::TidalVolume:
            return ReportSignalStoreUnit::Litres;
        case ReportSignalId::IeRatio:
        case ReportSignalId::SpO2:
            return ReportSignalStoreUnit::Percent;
        case ReportSignalId::Pulse:
            return ReportSignalStoreUnit::BeatsPerMinute;
        case ReportSignalId::FlowLimitation:
        case ReportSignalId::Snore:
        case ReportSignalId::TriggerCycleEvent:
        case ReportSignalId::Invalid:
        case ReportSignalId::Count:
            return ReportSignalStoreUnit::None;
    }
    return ReportSignalStoreUnit::None;
}

}  // namespace aircannect
