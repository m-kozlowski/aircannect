#pragma once

#include <vector>
#include "large_allocator.h"
#include "report_signal_store.h"
#include "storage_read_port.h"

namespace aircannect {

class ReportReadPlan;
class ReportSourceProgressReader;

// Contributions retain their sampling cadence; selection pools their weighted
// histograms, never their percentiles. Several contributions may share a session.
class ReportSessionStatistics {
public:
    static constexpr size_t HeaderBytes = 40;
    static constexpr size_t EntryBytes = 12;
    static constexpr size_t MaxBytes = AC_STORAGE_PREPARED_READ_MAX_BYTES;

    struct Entry {
        uint16_t session = 0;
        uint32_t interval_ms = 0;
        const uint8_t *metrics = nullptr;
        size_t size = 0;
        bool closed = false;
        std::shared_ptr<const LargeByteBuffer> owner;
    };

    // Collection and append
    // The caller has matched the file to the previous checkpoint. Only tails
    // without replayable sources are retained; the executor replaces the rest.
    ReportSnapshotStatus resume(StorageWritePayload previous,
                                uint32_t retained_signals, bool close_retained_tail,
                                const ReportReadPlan *replay = nullptr);
    bool accept(uint16_t session, uint32_t interval_ms, ReportSignalId signal,
                int32_t value_milli, bool expiration = false, bool closed = true);
    // Borrowed until the next contribution is selected or packed.
    ReportMetricAccumulator *contribution(uint16_t session, uint32_t interval_ms,
                                          ReportSignalId signal, bool closed);
    StorageWritePayload finish(const ReportSignalStoreNight &night,
                               int64_t closed_before_ms = 0);
    void clear();

    // Persisted identity and contribution views
    static bool matches(const LargeByteBuffer &bytes, const ReportSignalStoreNight &night);
    static bool matches(const StorageWritePayload &bytes, const ReportSignalStoreNight &night);
    static bool resumable(const LargeByteBuffer &bytes, const ReportSignalStoreNight &night,
                          int64_t closed_before_ms);
    static size_t entries_offset(const LargeByteBuffer &bytes);
    static bool next(const LargeByteBuffer &bytes, size_t &offset, Entry &entry);
    static bool next(const StorageWritePayload &bytes, StorageWritePayload::Cursor &cursor,
                     Entry &entry);
    static bool path(const ReportSignalStoreNight &night, char *out, size_t size);

private:
    struct Part {
        uint16_t session;
        uint32_t interval_ms;
        std::unique_ptr<ReportMetricAccumulator> metrics;
        size_t bytes = 0;
        std::shared_ptr<const LargeByteBuffer> packed;
        bool closed = true;
    };

    static constexpr size_t AccumulatorBytes = 2048; // State and allocation overhead.
    size_t find_working(uint16_t session, uint32_t interval_ms, bool closed) const;
    ReportSnapshotStatus resume_closed(const Entry &entry, bool extend, bool validated);
    bool account_current();
    bool pack_parts();
    std::vector<Part, LargeAllocator<Part>> parts_;
    size_t current_ = SIZE_MAX;
    size_t working_bytes_ = 0;
    size_t packed_bytes_ = HeaderBytes;
    ReportSignalId signal_ = ReportSignalId::Flow;
};

// Recover the published session contributions without rebuilding the night.
// Append supplies an already accepted source map and its backing plan.
class ReportSessionStatisticsReader {
public:
    explicit ReportSessionStatisticsReader(StorageReadPort &port);
    ~ReportSessionStatisticsReader();
    bool start(ReportSignalStoreMetadata metadata, std::shared_ptr<const NightCatalog> page = {});
    bool start_append(ReportSignalStoreMetadata metadata, int64_t closed_before_ms,
                      std::shared_ptr<const ReportReadPlan> resumed,
                      ReportSourceProgressReader previous);
    bool poll();
    bool active() const;
    const char *error() const;
    StorageWritePayload take_completed();

private:
    struct Runtime;
    Runtime *runtime_;
};

}  // namespace aircannect
