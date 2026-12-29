#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>
#include <vector>

#include "large_allocator.h"
#include "large_byte_buffer.h"
#include "night_catalog.h"
#include "report_night_summary.h"
#include "report_records.h"
#include "report_sources.h"
#include "storage_write_payload.h"

namespace aircannect {

class ReportSignalStoreService;
struct StorageScanEntryView;

static constexpr const char *REPORT_SIGNAL_STORE_ROOT =
    "/aircannect/report/v9/nights";
static constexpr int64_t REPORT_SIGNAL_STORE_BLOCK_MS =
    15LL * 60LL * 1000LL;
static constexpr uint32_t REPORT_SIGNAL_STORE_LOD_10S_MS = 10000;
static constexpr size_t REPORT_SIGNAL_STORE_MAX_BLOCKS = 128;
static constexpr size_t REPORT_SIGNAL_STORE_BLOCK_BITMAP_BYTES =
    REPORT_SIGNAL_STORE_MAX_BLOCKS / 8;
static constexpr int16_t REPORT_SIGNAL_STORE_MISSING_S16 = INT16_MIN;
// Zero in historical metadata may describe a partially written tile set.
static constexpr uint16_t REPORT_SIGNAL_STORE_PLANES_ONLY = UINT16_MAX;

enum class ReportSignalStoreEncoding : uint8_t {
    Signed16 = 1,
};

enum class ReportSignalStoreUnit : uint8_t {
    None = 0,
    LitresPerMinute,
    CentimetresWater,
    Seconds,
    BreathsPerMinute,
    Ratio,
    Litres,
    Percent,
    BeatsPerMinute,
};

enum class ReportSignalStoreLevel : uint8_t {
    Raw = 0,
    OneSecond,
    TenSeconds,
};

enum ReportSignalStoreLodFlag : uint8_t {
    REPORT_SIGNAL_STORE_LOD_1S = 1u << 0,
    REPORT_SIGNAL_STORE_LOD_10S = 1u << 1,
};

enum class ReportSampleStorage : uint8_t {
    Raw = 0,
    RawWithPresence = 1,
    Edf = 2,
};

inline bool report_edf_detail_signal(ReportSignalId signal) {
    return signal == ReportSignalId::Flow ||
        signal == ReportSignalId::MaskPressure ||
        signal == ReportSignalId::TriggerCycleEvent;
}

struct ReportSamplePresence {
    // The page stays reserved while its plot block is being overwritten.
    static constexpr uint16_t Rewriting = 0x8000;
    static constexpr size_t IndexBytes = REPORT_SIGNAL_STORE_MAX_BLOCKS * 2;
    static constexpr size_t Cells = REPORT_SIGNAL_STORE_BLOCK_MS / 40;
    static constexpr size_t PageBytes = (Cells + 7) / 8;
    static constexpr uint8_t LastMask = 0xff >> (PageBytes * 8 - Cells);
    static constexpr size_t MaxPages = 2 * REPORT_SIGNAL_STORE_MAX_BLOCKS;

    uint8_t bytes[IndexBytes] = {};
};

// Each replayed quarter ends with its envelopes and sample map. Only an
// append to an older RAW generation also needs the leading digital words.
struct ReportEdfQuarter {
    static constexpr size_t RawBytes = ReportSamplePresence::Cells * 2;
    static constexpr size_t SecondsBytes = REPORT_SIGNAL_STORE_BLOCK_MS / 1000 * 4;
    static constexpr size_t Bytes = SecondsBytes + ReportSamplePresence::PageBytes;

    static size_t working_bytes(ReportSampleStorage storage) {
        return storage == ReportSampleStorage::Edf ? Bytes : RawBytes + Bytes;
    }

    static size_t seconds_offset(const LargeByteBuffer &block) {
        return block.size() - Bytes;
    }

    static size_t presence_offset(const LargeByteBuffer &block) {
        return block.size() - ReportSamplePresence::PageBytes;
    }

    static void clear(LargeByteBuffer &block, int16_t missing);
    static void accept(LargeByteBuffer &block, int16_t missing,
                       size_t first, const uint8_t *words, size_t count);
    static bool full(const LargeByteBuffer &block);
};

inline uint32_t report_grid_phase(int64_t timestamp_ms, uint32_t interval_ms) {
    int64_t phase = timestamp_ms % interval_ms;
    if (phase < 0) phase += interval_ms;
    return static_cast<uint32_t>(phase);
}

struct ReportSignalStoreTrack {
    SleepDayId sleep_day;
    SourceRevision source_revision;
    ReportSignalId signal = ReportSignalId::Invalid;
    ReportSignalStoreEncoding encoding =
        ReportSignalStoreEncoding::Signed16;
    ReportSignalStoreUnit unit = ReportSignalStoreUnit::None;
    uint8_t lod_mask = 0;
    ReportSampleStorage storage = ReportSampleStorage::Raw;
    uint8_t lod_bank = 0;
    uint16_t track_index = 0;
    uint16_t block_slot_count = 0;
    uint16_t present_block_count = 0;
    uint32_t generation = 0;
    uint32_t sample_interval_ms = 0;
    float value_scale = 0.001f;
    float value_offset = 0.0f;
    int16_t missing_value = REPORT_SIGNAL_STORE_MISSING_S16;
    bool fixed_header = false;
    uint32_t grid_phase_ms = 0;
    int64_t first_block_start_ms = 0;
    int64_t first_valid_sample_ms = 0;
    int64_t last_valid_sample_ms = 0;
    uint64_t valid_sample_count = 0;
    uint64_t expected_sample_count = 0;
    uint8_t present_blocks[REPORT_SIGNAL_STORE_BLOCK_BITMAP_BYTES] = {};
    // Borrowed from the metadata or builder. Page zero means full for a
    // present block and absent otherwise.
    const uint8_t *presence = nullptr;

    static ReportSignalStoreTrack format_for(const ReportSeriesDescriptor &series,
                                             const EdfSignalScale *scale,
                                             int64_t timestamp_ms);
    bool same_format(const ReportSignalStoreTrack &other) const;
    uint16_t presence_page(size_t slot) const;
    bool rewriting(size_t slot) const;
    NightCatalogTimeRange block_write_window(
        size_t slot, const NightCatalogTimeRange *changed_samples) const;

    bool block_present(size_t slot) const {
        return slot < block_slot_count && (present_blocks[slot / 8] & (1u << (slot % 8))) != 0;
    }

    // Physical planes only. EDF detail still uses the RAW grid on the wire.
    bool has_level(ReportSignalStoreLevel level) const {
        switch (level) {
            case ReportSignalStoreLevel::Raw: return storage != ReportSampleStorage::Edf;
            case ReportSignalStoreLevel::OneSecond: return (lod_mask & REPORT_SIGNAL_STORE_LOD_1S) != 0;
            case ReportSignalStoreLevel::TenSeconds: return (lod_mask & REPORT_SIGNAL_STORE_LOD_10S) != 0;
        }
        return false;
    }
};

struct ReportSignalStoreFilePayload {
    ReportSignalStoreTrack track;

    bool valid() const;
};

struct ReportSignalStorePlaneRange {
    size_t offset = 0;
    size_t length = 0;
    uint32_t interval_ms = 0;
    uint32_t cell_count = 0;
    bool envelope = false;
    uint16_t block_bytes = 0;
};

struct ReportSignalStoreFileView {
    ReportSignalStoreTrack track;
    ReportSignalStoreLevel level = ReportSignalStoreLevel::Raw;
    const uint8_t *bytes = nullptr;
    size_t length = 0;
    uint32_t plane_block_bytes = 0;
    uint32_t plane_interval_ms = 0;
    uint32_t plane_cell_count = 0;
    uint32_t samples_per_block = 0;
};

class ReportSignalStoreFileCodec {
public:
    static constexpr uint16_t LegacyVersion = 2;
    static constexpr uint16_t Version = 3;
    static constexpr size_t HeaderBytes = 192;
    static constexpr size_t MaxBlockBytes = 45000;

    // Typed tracks come from the builder or decoded night metadata. These
    // methods check requested ranges, not the entire track again. One file
    // per level; slot is the bitmap slot, not the packed ordinal.
    static std::shared_ptr<const LargeByteBuffer> encode_header(
        const ReportSignalStoreTrack &track,
        ReportSignalStoreLevel level);
    static std::shared_ptr<const LargeByteBuffer> encode_block(
        const ReportSignalStoreTrack &track,
        ReportSignalStoreLevel level,
        size_t slot,
        const int16_t *raw);

    // Optional OneSecond output for the same track/slots, with or without its
    // combined header. Used only when encoding TenSeconds.
    static std::shared_ptr<const LargeByteBuffer> encode_blocks(
        const ReportSignalStoreTrack &track,
        ReportSignalStoreLevel level,
        size_t first_slot,
        const int16_t *const *raw_blocks,
        size_t block_count,
        bool include_header = false,
        const LargeByteBuffer *one_second = nullptr);

    // Only v2 files carry their own published range.
    static bool inspect(const uint8_t *bytes,
                        size_t length,
                        ReportSignalStoreFileView &view,
                        const ReportSignalStoreTrack *published = nullptr);

    static bool file_size(const ReportSignalStoreTrack &track,
                          ReportSignalStoreLevel level,
                          size_t &size);
    static bool plane_range(const ReportSignalStoreFileView &view,
                            int64_t block_start_ms,
                            ReportSignalStoreLevel level,
                            ReportSignalStorePlaneRange &range);
    static bool plane_range(const ReportSignalStoreTrack &track,
                            int64_t first_block_start_ms,
                            size_t block_count,
                            ReportSignalStoreLevel level,
                            ReportSignalStorePlaneRange &range);

    static bool sample(const ReportSignalStoreFileView &view,
                       int64_t timestamp_ms,
                       bool &present,
                       int32_t &value_milli);
    static bool sample_raw(const ReportSignalStoreFileView &view,
                           int64_t timestamp_ms,
                           bool &present,
                           int16_t &raw);
    static bool physical_value(const ReportSignalStoreTrack &track,
                               int16_t raw, int32_t &value_milli);
};

enum ReportSignalStoreNightFlag : uint32_t {
    REPORT_SIGNAL_STORE_NIGHT_SUMMARY_AVAILABLE = 1u << 0,
    REPORT_SIGNAL_STORE_NIGHT_OPEN_SESSION = 1u << 1,
    REPORT_SIGNAL_STORE_NIGHT_TIME_UNRESOLVED = 1u << 2,
    REPORT_SIGNAL_STORE_NIGHT_REBUILD_PLOTS = 1u << 3,
};

struct ReportSignalStoreNight {
    SleepDayId sleep_day;
    SourceRevision source_revision;
    // A daily summary update can reuse files published under an earlier revision.
    SourceRevision payload_revision;
    // Sources already found unable to reproduce this saved report; zero if none.
    SourceRevision rejected_source_revision;
    int64_t day_start_ms = 0;
    int64_t day_end_ms = 0;
    uint64_t closed_therapy_duration_ms = 0;
    uint32_t generation = 0;
    uint32_t flags = 0;
    // Optional completion for this generation and its data revision.
    uint16_t compression_version = 0;
    int32_t timezone_offset_minutes = 0;
    uint8_t available_event_mask = 0;
    uint8_t source_flags = 0;
    uint8_t checkpoint_slot = 0;
    bool fixed_signal_headers = false;
    // Zero selects the standalone event file of an older publication.
    uint32_t checkpoint_size = 0;
    uint32_t event_count = 0;
    uint32_t requested_signal_mask = 0;
    uint32_t missing_required_signal_mask = 0;
    uint32_t missing_optional_signal_mask = 0;
    uint8_t requested_event_mask = 0;
    uint8_t missing_event_mask = 0;
    ReportNightMetrics metrics;
    ReportCalculatedMetrics statistics;
    ReportTherapySettings settings;
    ReportDailyStatistics daily_statistics;
    ReportEventCounts events;
    const NightCatalogTimeRange *sessions = nullptr;
    size_t session_count = 0;
    const ReportSignalStoreTrack *tracks = nullptr;
    size_t track_count = 0;

    SourceRevision data_revision() const {
        return payload_revision.valid() ? payload_revision : source_revision;
    }
};

struct ReportSignalStoreNightView {
    ReportSignalStoreNight night;
    const uint8_t *session_records = nullptr;
    const uint8_t *track_records = nullptr;
    // The index offsets are absolute. Older versions reserve these fields.
    const uint8_t *presence_base = nullptr;

    bool session(size_t index, NightCatalogTimeRange &range) const;
    bool track(size_t index, ReportSignalStoreTrack &track) const;
};

// Construction from external bytes validates once. Producers and downstream
// owners carry the accepted view together with the buffer it borrows.
struct ReportSignalStoreMetadata {
    ReportSignalStoreMetadata() = default;
    explicit ReportSignalStoreMetadata(
        std::shared_ptr<const LargeByteBuffer> bytes);
    ReportSignalStoreMetadata(std::shared_ptr<const LargeByteBuffer> bytes,
                              const ReportSignalStoreNightView &accepted);

    std::shared_ptr<const LargeByteBuffer> metadata;
    ReportSignalStoreNightView view;
};

// Transient sample bounds in night metadata order. An empty range means
// the track did not change. Only a proven continuous append supplies them.
using ReportPlotChanges = std::vector<NightCatalogTimeRange, LargeAllocator<NightCatalogTimeRange>>;

class ReportSignalStoreBundle {
public:
    ReportSignalStoreBundle() = default;
    ~ReportSignalStoreBundle();

    ReportSignalStoreBundle(const ReportSignalStoreBundle &) = delete;
    ReportSignalStoreBundle &operator=(
        const ReportSignalStoreBundle &) = delete;

    SleepDayId sleep_day;
    SourceRevision source_revision;
    uint32_t generation = 0;
    std::shared_ptr<const LargeByteBuffer> metadata;
    ReportSignalStoreNightView metadata_view;
    std::shared_ptr<const LargeByteBuffer> checkpoint;
    std::shared_ptr<const LargeByteBuffer> histogram;
    StorageWritePayload session_statistics;
    uint8_t checkpoint_slot = 0;
    std::shared_ptr<const ReportPlotChanges> plot_changes;

    size_t signal_count() const { return signal_count_; }
    const ReportSignalStoreFilePayload *signal(size_t index) const;
    // Diagnostic check, not part of the production handoff between owners.
    bool valid() const;

private:
    bool allocate_signals(size_t count);

    ReportSignalStoreFilePayload *signals_ = nullptr;
    size_t signal_count_ = 0;

    friend class ReportSignalStoreBuilder;
};

class ReportSignalStoreNightCodec {
public:
    // One node per indexed track, linked by the builder for a single quarter.
    struct RewriteTrack {
        size_t metadata_index = 0;
        const RewriteTrack *next = nullptr;
    };

    static ReportSignalStoreMetadata repair_date(
        const ReportSignalStoreMetadata &saved, SleepDayId day,
        SourceRevision revision, uint32_t generation);
    static constexpr size_t MaxBytes = 64 * 1024;
    static constexpr uint16_t Version = 8;
    static constexpr size_t ExtraStatisticsOffset = 520;
    static constexpr size_t LeakDurationOffset = ExtraStatisticsOffset +
        (ReportCalculatedMetrics::Count - 8) * 24;
    static constexpr size_t DailyStatisticsOffset = LeakDurationOffset + 24;
    static constexpr size_t HeaderBytes = DailyStatisticsOffset + ReportDailyStatistics::WireBytes;
    static constexpr size_t SessionBytes = 16;
    static constexpr size_t TrackBytes = 88;

    static std::shared_ptr<const LargeByteBuffer> encode(
        const ReportSignalStoreNight &night,
        ReportSignalStoreNightView *view = nullptr);
    static bool decode(const uint8_t *bytes,
                       size_t length,
                       ReportSignalStoreNightView &view);

    static ReportSignalStoreMetadata with_daily_summary(
        const ReportSignalStoreMetadata &saved,
        const ReportSignalStoreNight &summary);

    // Copy accepted metadata, preserving its report identity and record bytes.
    static ReportSignalStoreMetadata mark_rewrite(
        const ReportSignalStoreMetadata &saved, const RewriteTrack &tracks, size_t slot);
    static ReportSignalStoreMetadata reject_revision(
        const ReportSignalStoreMetadata &saved,
        SourceRevision revision);
    static ReportSignalStoreMetadata with_compression_version(
        const ReportSignalStoreMetadata &saved,
        uint16_t version);

private:
    // The builder packs track indexes before releasing its working set.
    // Freeze that buffer once the checkpoint size is known.
    friend class ReportSignalStoreBuilder;
    static std::unique_ptr<LargeByteBuffer> prepare(
        const ReportSignalStoreNight &night, ReportSignalStoreNightView *view);
    static std::shared_ptr<const LargeByteBuffer> finish(
        std::unique_ptr<LargeByteBuffer> bytes, ReportSignalStoreNightView &view,
        const LargeByteBuffer &checkpoint);

    static void encode_header(uint8_t *bytes, size_t total_bytes,
                              const ReportSignalStoreNight &night);
    static ReportSignalStoreMetadata rewrite(
        const ReportSignalStoreMetadata &saved,
        ReportSignalStoreNightView &updated,
        const RewriteTrack *marks = nullptr, size_t slot = 0);
};

struct ReportSignalStoreEventFileData {
    SleepDayId sleep_day;
    SourceRevision source_revision;
    uint32_t generation = 0;
    int64_t first_block_start_ms = 0;
    uint16_t block_slot_count = 0;
    const ReportEventRecord *events = nullptr;
    size_t event_count = 0;
};

struct ReportEventRange {
    size_t offset = 0;
    size_t length = 0;

    // Events occupy the end of their file in both layouts.
    size_t file_size() const { return offset + length; }
};

struct ReportSignalStoreEventFileView {
    SleepDayId sleep_day;
    SourceRevision source_revision;
    uint32_t generation = 0;
    int64_t first_block_start_ms = 0;
    uint16_t block_slot_count = 0;
    uint32_t event_count = 0;
    const uint8_t *bytes = nullptr;
    size_t length = 0;
    const uint8_t *block_directory = nullptr;
    const uint8_t *event_records = nullptr;
    uint8_t present_blocks[REPORT_SIGNAL_STORE_BLOCK_BITMAP_BYTES] = {};
};

class ReportSignalStoreEventCodec {
public:
    static std::shared_ptr<const LargeByteBuffer> repair_identity(
        const ReportSignalStoreEventFileView &accepted, SleepDayId day,
        SourceRevision revision, uint32_t generation);
    static constexpr uint16_t Version = 1;
    static constexpr size_t HeaderBytes = 96;
    static constexpr size_t BlockDirectoryBytes = 8;
    static constexpr size_t EventBytes = 16;

    static std::shared_ptr<const LargeByteBuffer> encode(
        const ReportSignalStoreEventFileData &data);
    static bool inspect(const uint8_t *bytes,
                        size_t length,
                        ReportSignalStoreEventFileView &view);
    static bool locate(const ReportSignalStoreNight &night, char *path,
                       size_t path_size, ReportEventRange &range);
    static bool block(const ReportSignalStoreEventFileView &view,
                      int64_t block_start_ms,
                      uint32_t &first_event,
                      uint32_t &event_count);
    static bool event(const ReportSignalStoreEventFileView &view,
                      size_t index,
                      ReportEventRecord &event);

private:
    static bool file_size(int64_t block_slot_count, size_t event_count, size_t &size);
};

bool report_signal_store_night_path(SleepDayId sleep_day,
                                    char *out,
                                    size_t out_size,
                                    bool retained_history = false);
// Both directory paths are returned without a trailing slash.
bool report_signal_store_night_directory(SleepDayId sleep_day,
                                         char *out,
                                         size_t out_size);
bool report_signal_store_generation_path(SleepDayId sleep_day,
                                         uint32_t generation,
                                         char *out,
                                         size_t out_size);
bool report_signal_store_generation_directory(const StorageScanEntryView &entry,
                                              const char *base,
                                              uint32_t &generation);
bool report_signal_store_signal_path(const ReportSignalStoreTrack &track,
                                     ReportSignalStoreLevel level,
                                     char *out,
                                     size_t out_size);
bool report_signal_store_presence_path(const ReportSignalStoreTrack &track,
                                       char *out,
                                       size_t out_size);
bool report_signal_store_events_path(SleepDayId sleep_day,
                                     uint32_t generation,
                                     char *out,
                                     size_t out_size);

bool report_signal_store_track_valid(const ReportSignalStoreTrack &track);
ReportSignalStoreUnit report_signal_store_unit(ReportSignalId signal);

}  // namespace aircannect
