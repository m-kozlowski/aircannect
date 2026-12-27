#include "report_session_statistics.h"

#include <cstdio>
#include <cstring>
#include <algorithm>
#include "little_endian.h"
#include "large_object.h"
#include "report_executor.h"
#include "report_published_edf_loader.h"
#include "string_util.h"

namespace aircannect {
using namespace LittleEndian;

bool ReportSessionStatistics::account_current() {
    if (current_ == SIZE_MAX) return true;

    auto &part = parts_[current_];
    const size_t bytes = AccumulatorBytes + part.metrics->bin_bytes();
    working_bytes_ += bytes - part.bytes;
    part.bytes = bytes;
    return working_bytes_ <= Memory::buffer_budget(MaxBytes, 64 * 1024) || pack_parts();
}

bool ReportSessionStatistics::pack_parts() {
    // The wire format pools repeated session/cadence contributions. Retire
    // dense working histograms without restoring them when that session recurs.
    for (auto &part : parts_) {
        if (!part.metrics) continue;

        auto packed = part.metrics->snapshot();
        if (!packed || packed_bytes_ > MaxBytes - EntryBytes ||
            packed->size() > MaxBytes - packed_bytes_ - EntryBytes) return false;

        packed_bytes_ += EntryBytes + packed->size();
        part.packed = std::move(packed);
        part.metrics.reset();
        part.bytes = 0;
    }

    working_bytes_ = 0;
    current_ = SIZE_MAX;
    return true;
}

bool ReportSessionStatistics::accept(uint16_t session, uint32_t interval_ms,
    ReportSignalId signal, int32_t value_milli, bool expiration, bool closed) {
    if (!interval_ms) return true;

    auto *metrics = contribution(session, interval_ms, signal, closed);
    return metrics && (expiration ? metrics->accept_expiration_time(value_milli)
        : metrics->accept(signal, value_milli, interval_ms));
}

size_t ReportSessionStatistics::find_working(
    uint16_t session, uint32_t interval_ms, bool closed) const {
    for (size_t i = 0; i < parts_.size(); ++i) {
        const auto &part = parts_[i];
        if (part.metrics && part.session == session && part.interval_ms == interval_ms &&
            part.closed == closed) return i;
    }
    return parts_.size();
}

ReportMetricAccumulator *ReportSessionStatistics::contribution(
    uint16_t session, uint32_t interval_ms, ReportSignalId signal, bool closed) {
    if (current_ == SIZE_MAX || parts_[current_].session != session ||
        parts_[current_].interval_ms != interval_ms || parts_[current_].closed != closed ||
        signal_ != signal) {
        if (!account_current()) return nullptr;
        const size_t index = find_working(session, interval_ms, closed);
        if (index == parts_.size()) {
            auto metrics = std::unique_ptr<ReportMetricAccumulator>(
                new (std::nothrow) ReportMetricAccumulator);

            if (!metrics || !metrics->begin(UINT32_MAX)) return nullptr;
            try {
                parts_.push_back({session, interval_ms, std::move(metrics), 0, {}, closed});
            } catch (const std::bad_alloc &) { return nullptr; }
        }
        current_ = index;
        signal_ = signal;
    }

    return parts_[current_].metrics.get();
}

ReportSnapshotStatus ReportSessionStatistics::resume_closed(
    const Entry &entry, bool extend, bool validated) {
    std::unique_ptr<ReportMetricAccumulator> fresh;
    ReportMetricAccumulator *target = nullptr;
    size_t available = 0;
    if (extend) {
        if (!account_current()) return ReportSnapshotStatus::AllocationFailed;

        available = Memory::buffer_budget(MaxBytes, 64 * 1024) - working_bytes_;
        const auto index = find_working(entry.session, entry.interval_ms, true);
        if (index < parts_.size()) {
            current_ = index;
            target = parts_[index].metrics.get();
        } else if (available >= AccumulatorBytes) {
            available -= AccumulatorBytes;
            fresh.reset(new (std::nothrow) ReportMetricAccumulator);
            target = fresh.get();
        }
    }

    if (!target) {
        // Segmented entries came directly from finish() in this run.
        if (!validated && ReportMetricAccumulator::read_snapshot(entry.metrics, entry.size)
                != ReportSnapshotStatus::Ready) return ReportSnapshotStatus::Invalid;
        return ReportSnapshotStatus::KeepPacked;
    }

    const auto status = target->merge_snapshot(entry.metrics, entry.size, available);
    if (status == ReportSnapshotStatus::AllocationFailed) return ReportSnapshotStatus::KeepPacked;
    if (status != ReportSnapshotStatus::Ready || !fresh) return status;

    try {
        parts_.push_back({entry.session, entry.interval_ms, std::move(fresh), 0, {}, true});
    } catch (const std::bad_alloc &) { return ReportSnapshotStatus::AllocationFailed; }
    current_ = parts_.size() - 1;
    return ReportSnapshotStatus::Ready;
}

ReportSnapshotStatus ReportSessionStatistics::resume(StorageWritePayload previous,
    uint32_t retained_signals, bool close_retained_tail, const ReportReadPlan *replay) {
    clear();

    // Reserve the working set for sessions that can receive samples. A late
    // source may extend a session other than the last one.
    std::unique_ptr<LargeByteBuffer> active;
    if (replay && replay->session_count()) {
        active = LargeByteBuffer::allocate(replay->session_count());
        if (active) {
            memset(active->data(), 0, active->size());
            for (size_t i = 0; i < replay->operation_count(); ++i) {
                const auto &op = *replay->operation(i);
                if (op.mapping_count) active->data()[op.session_index] = 1;
            }
        }
    }

    StorageWritePayload::Cursor cursor;
    cursor.offset = entries_offset(*previous.bytes);
    while (previous.span(cursor)) {
        Entry entry;
        if (!next(previous, cursor, entry)) return ReportSnapshotStatus::Invalid;
        if (!entry.closed && !retained_signals) continue;

        std::shared_ptr<const LargeByteBuffer> packed;
        if (entry.closed) {
            const bool extend = !replay ||
                (active && entry.session < active->size() && active->data()[entry.session]);
            const auto status = resume_closed(entry, extend, previous.buffers != nullptr);
            if (status == ReportSnapshotStatus::Ready) continue;
            if (status != ReportSnapshotStatus::KeepPacked) return status;

            packed = LargeByteBuffer::slice(entry.owner,
                entry.metrics - entry.owner->data(), entry.size);
        } else {
            // Leave room to recover the only remaining copy of a missing track.
            if (!pack_parts()) return ReportSnapshotStatus::AllocationFailed;
            ReportMetricAccumulator retained;
            const auto status = ReportMetricAccumulator::read_snapshot(entry.metrics, entry.size, &retained);
            if (status != ReportSnapshotStatus::Ready) return status;

            retained.retain_signals(retained_signals);
            packed = retained.snapshot();
        }
        if (!packed) return ReportSnapshotStatus::AllocationFailed;

        const size_t size = packed->size();
        if (packed_bytes_ > MaxBytes - EntryBytes ||
            size > MaxBytes - packed_bytes_ - EntryBytes) return ReportSnapshotStatus::AllocationFailed;

        try {
            parts_.push_back({entry.session, entry.interval_ms, {}, 0, std::move(packed),
                              entry.closed || close_retained_tail});
        } catch (const std::bad_alloc &) { return ReportSnapshotStatus::AllocationFailed; }
        packed_bytes_ += EntryBytes + size;
    }
    return ReportSnapshotStatus::Ready;
}

StorageWritePayload ReportSessionStatistics::finish(
    const ReportSignalStoreNight &night, int64_t closed_before_ms) {
    if (!pack_parts()) return {};

    // Keep payload owners; only the file and contribution headers are new.
    auto headers = LargeByteBuffer::allocate(HeaderBytes + parts_.size() * EntryBytes);
    auto buffers = std::shared_ptr<StorageWriteBuffers>(
        LargeObject::create<StorageWriteBuffers>(), LargeObject::destroy<StorageWriteBuffers>);
    if (!headers || !buffers || !buffers->allocate(parts_.size() * 2)) return {};

    auto *p = headers->data();
    memset(p, 0, HeaderBytes);
    put_le16(p, 2);
    put_le16(p + 2, HeaderBytes);
    put_le32(p + 4, packed_bytes_);
    put_le32(p + 8, night.sleep_day.epoch_days());
    put_le32(p + 12, night.generation);
    put_le64(p + 16, night.data_revision().value());
    put_le16(p + 24, night.session_count);
    p[26] = night.checkpoint_slot;
    put_le64(p + 32, static_cast<uint64_t>(closed_before_ms));
    p += HeaderBytes;

    for (size_t i = 0; i < parts_.size(); ++i) {
        const auto &part = parts_[i];
        const auto &metrics = part.packed;
        memset(p, 0, EntryBytes);
        put_le16(p, part.session);
        p[2] = part.closed ? 1 : 0;
        put_le32(p + 4, part.interval_ms);
        put_le32(p + 8, metrics->size());
        p += EntryBytes;
    }

    const auto header_owner = LargeByteBuffer::freeze(std::move(headers));
    StorageWritePayload output;
    output.bytes = LargeByteBuffer::slice(header_owner, 0, HeaderBytes);
    if (!output.bytes) return {};

    for (size_t i = 0; i < parts_.size(); ++i) {
        auto entry = LargeByteBuffer::slice(header_owner, HeaderBytes + i * EntryBytes, EntryBytes);
        if (!entry) return {};

        *buffers->append() = std::move(entry);
        *buffers->append() = std::move(parts_[i].packed);
    }
    output.buffers = std::move(buffers);
    clear();
    return output;
}

void ReportSessionStatistics::clear() {
    decltype(parts_){}.swap(parts_);
    current_ = SIZE_MAX;
    working_bytes_ = 0;
    packed_bytes_ = HeaderBytes;
}

namespace {
bool matches_header(const LargeByteBuffer &bytes, size_t length,
                    const ReportSignalStoreNight &night) {
    if (bytes.size() < 32 || length > ReportSessionStatistics::MaxBytes) return false;
    const auto *p = bytes.data();
    const auto version = get_le16(p);
    const size_t header = version == 1 ? 32 : ReportSessionStatistics::HeaderBytes;
    return (version == 1 || version == 2) && bytes.size() >= header &&
        get_le16(p + 2) == header &&
        get_le32(p + 4) == length &&
        get_le32(p + 8) == uint32_t(night.sleep_day.epoch_days()) &&
        get_le32(p + 12) == night.generation &&
        get_le64(p + 16) == night.data_revision().value() &&
        get_le16(p + 24) == night.session_count && p[26] == night.checkpoint_slot;
}
} // namespace

bool ReportSessionStatistics::matches(const LargeByteBuffer &bytes,
                                      const ReportSignalStoreNight &night) {
    return matches_header(bytes, bytes.size(), night);
}

bool ReportSessionStatistics::matches(const StorageWritePayload &bytes,
                                      const ReportSignalStoreNight &night) {
    return bytes.bytes && matches_header(*bytes.bytes, bytes.size(), night);
}

bool ReportSessionStatistics::resumable(const LargeByteBuffer &bytes,
    const ReportSignalStoreNight &night, int64_t closed_before_ms) {
    return matches(bytes, night) && get_le16(bytes.data()) == 2 &&
        static_cast<int64_t>(get_le64(bytes.data() + 32)) == closed_before_ms;
}

size_t ReportSessionStatistics::entries_offset(const LargeByteBuffer &bytes) {
    return get_le16(bytes.data() + 2);
}

bool ReportSessionStatistics::next(const LargeByteBuffer &bytes, size_t &offset,
                                  Entry &entry) {
    if (offset > bytes.size() || bytes.size() - offset < EntryBytes) return false;
    const auto *p = bytes.data() + offset;
    entry.session = get_le16(p);
    entry.interval_ms = get_le32(p + 4);
    entry.size = get_le32(p + 8);
    entry.closed = get_le16(bytes.data()) == 2 && p[2] == 1;
    if (entry.session >= get_le16(bytes.data() + 24) || !entry.interval_ms ||
        (get_le16(bytes.data()) == 2 && p[2] > 1) ||
        entry.interval_ms > REPORT_SIGNAL_STORE_BLOCK_MS ||
        entry.size > bytes.size() - offset - EntryBytes) return false;

    entry.metrics = p + EntryBytes;
    offset += EntryBytes + entry.size;
    return true;
}

bool ReportSessionStatistics::next(const StorageWritePayload &bytes,
    StorageWritePayload::Cursor &cursor, Entry &entry) {
    if (!bytes.buffers) {
        if (!next(*bytes.bytes, cursor.offset, entry)) return false;
        entry.owner = bytes.bytes;
        return true;
    }

    // Only finish() produces segmented data; loaded files use the decoder above.
    const auto &header = bytes.span(cursor);
    if (!header || header->size() - cursor.offset < EntryBytes) return false;

    const auto *p = header->data() + cursor.offset;
    entry.session = get_le16(p);
    entry.closed = p[2] == 1;
    entry.interval_ms = get_le32(p + 4);
    entry.size = get_le32(p + 8);
    cursor.offset += EntryBytes;

    entry.owner = bytes.span(cursor);
    if (!entry.owner || entry.size > entry.owner->size() - cursor.offset) return false;

    entry.metrics = entry.owner->data() + cursor.offset;
    cursor.offset += entry.size;
    return true;
}

bool ReportSessionStatistics::path(const ReportSignalStoreNight &night,
                                   char *out, size_t size) {
    char directory[AC_STORAGE_PATH_MAX];
    if (!report_signal_store_generation_path(night.sleep_day, night.generation,
                                              directory, sizeof(directory))) return false;
    const int count = snprintf(out, size, "%s/sessions.%u.bin", directory,
                               unsigned(night.checkpoint_slot));
    return count > 0 && size_t(count) < size;
}

struct ReportSessionStatisticsReader::Runtime : ReportExecutionSink {
    StorageReadPort &port;
    ReportSignalStoreMetadata metadata;
    std::vector<NightCatalogTimeRange, LargeAllocator<NightCatalogTimeRange>> sessions;
    ReportSessionStatistics statistics;
    ReportSignalStoreTrack track;
    int64_t closed_before_ms = 0;
    size_t track_index = 0;

    ReportPublishedEdfLoader loader;
    std::shared_ptr<const NightCatalog> page;
    std::shared_ptr<const ReportReadPlan> resumed;
    ReportSourceProgressReader previous;
    ReportExecutor executor;
    bool recovered_pressure = false;
    uint64_t valid = 0;
    int64_t first_valid = 0;
    int64_t last_valid = 0;

    ReportSignalStoreTrack ratio;
    size_t slot = 0;
    size_t sample = 0;
    size_t session = 0;
    bool paired = false;
    OperationTicket ticket;
    StoragePreparedRead prepared;
    std::shared_ptr<const LargeByteBuffer> raw;
    std::shared_ptr<const LargeByteBuffer> ratio_raw;
    StorageWritePayload completed;
    size_t expected = 0;
    char error[AC_STORAGE_ERROR_MAX] = {};
    enum class Phase { Replay, Edf, Select, Read, Wait, Samples, Done } phase = Phase::Done;
    bool reading_ratio = false;

    explicit Runtime(StorageReadPort &owner) : port(owner) {}
    ~Runtime() { release(); }

    void release() {
        if (ticket.valid()) port.abandon(ticket);
        ticket = {};
        if (prepared.valid()) port.release_prepared(prepared);
        prepared = {};
        port.release_handle();
    }

    void fail(const char *reason) {
        copy_cstr(error, sizeof(error), reason);
        phase = Phase::Done;
        executor.reset();
        loader.clear();
        release();
        raw.reset();
        ratio_raw.reset();
        statistics.clear();
    }

    int64_t block_start() const {
        return track.first_block_start_ms + slot * REPORT_SIGNAL_STORE_BLOCK_MS;
    }

    static int64_t first_sample(const ReportSignalStoreTrack &t, int64_t block) {
        const int64_t remainder = (block - t.grid_phase_ms) % t.sample_interval_ms;
        return block + (remainder ? t.sample_interval_ms - remainder : 0);
    }

    static bool pressure(const ReportSignalStoreTrack &source) {
        return source.signal == ReportSignalId::MaskPressure && source.sample_interval_ms == 40 &&
               source.valid_sample_count;
    }

    // Only pressure contributes metrics at 25 Hz. Process it first so an
    // incomplete EDF can be discarded without mixing it with RAW history.
    bool use_raw(bool recovered) {
        if (!recovered && !track.has_level(ReportSignalStoreLevel::Raw)) {
            fail("session_statistics_samples_unavailable");
            return true;
        }

        executor.reset();
        loader.clear();
        page.reset();
        previous = {};
        resumed.reset();
        if (!recovered) statistics.clear();

        recovered_pressure = recovered;
        valid = 0;
        track_index = 0;
        phase = Phase::Select;
        return true;
    }

    bool replay() {
        const auto &night = metadata.view.night;
        while (track_index < night.track_count) {
            metadata.view.track(track_index, track);
            if (pressure(track)) break;
            ++track_index;
        }
        if (track_index == night.track_count) return use_raw(true);

        if (!resumed && !loader.matches(metadata)) {
            using Result = ReportPublishedEdfLoader::Result;
            switch (loader.poll(port, metadata, page)) {
                case Result::Waiting: return false;
                case Result::Progress: return true;
                case Result::Unavailable: return use_raw(false);
                case Result::Failed: fail("session_statistics_sources_failed"); return true;
                case Result::Ready: closed_before_ms = loader.closed_before_ms(); break;
            }
        }

        const uint16_t index = track_index;
        const auto plan = resumed
            ? ReportPlanner::published_prefix(*resumed, previous, metadata.view, index)
            : ReportPlanner::published_edf(loader.publication(), loader.sources(),
                {night.day_start_ms, night.day_end_ms}, &index, 1);

        if (plan.status == ReportPlanStatus::AllocationFailed) {
            fail("session_statistics_alloc");
            return true;
        }
        if (!plan.ready()) return use_raw(false);

        valid = 0;
        first_valid = last_valid = 0;
        executor.begin(port);
        if (executor.start(plan.plan, *this, night.generation) != OperationAdmission::Accepted) {
            fail("session_statistics_edf_rejected");
            return true;
        }

        phase = Phase::Edf;
        return true;
    }

    bool read_edf() {
        const bool worked = executor.poll(1);
        const auto status = executor.status();
        if (status.active()) return worked;

        if (status.state != ReportExecutorState::Complete) {
            const char *reason = executor.storage_error();
            if (status.error == ReportExecutorError::StorageFailed &&
                (!strcmp(reason, "read_not_found") || !strcmp(reason, "storage_file_changed") ||
                 !strcmp(reason, "read_offset_out_of_range"))) {
                return use_raw(false);
            }

            fail(*reason ? reason : "session_statistics_edf_failed");
            return true;
        }

        if (!coverage_matches()) return use_raw(false);
        executor.reset();
        ++track_index;
        phase = Phase::Replay;
        return true;
    }

    bool coverage_matches() const {
        return valid == track.valid_sample_count && first_valid == track.first_valid_sample_ms &&
               last_valid == track.last_valid_sample_ms;
    }

    uint32_t duration(uint16_t index, int64_t timestamp) const {
        return std::min<int64_t>(track.sample_interval_ms, sessions[index].end_ms - timestamp);
    }

    bool add(uint16_t index, int64_t timestamp, int32_t value) {
        if (pressure(track)) {
            if (!valid || timestamp < first_valid) first_valid = timestamp;
            if (!valid || timestamp > last_valid) last_valid = timestamp;
            ++valid;
        }

        return statistics.accept(index, duration(index, timestamp), track.signal, value,
                                 false, timestamp < closed_before_ms);
    }

    bool accept_series(uint16_t index, const ReportSeriesDescriptor &series,
                       const ReportSeriesSample &point) override {
        return add(index, point.timestamp_ms, report_series_canonical_value_milli(series, point.value_milli));
    }

    bool accept_event(uint16_t, const ReportEventRecord &) override { return false; }

    bool select() {
        if (track_index == metadata.view.night.track_count) {
            completed = statistics.finish(metadata.view.night, closed_before_ms);
            if (!completed) fail("session_statistics_alloc");
            phase = Phase::Done;
            port.release_handle();
            return true;
        }

        metadata.view.track(track_index, track);
        if (!report_signal_has_metric_consumer(track.signal) || !track.valid_sample_count ||
            (recovered_pressure && pressure(track)) || slot == track.block_slot_count) {
            if (!recovered_pressure && pressure(track) && !coverage_matches()) {
                fail("session_statistics_samples_unavailable");
                return true;
            }
            valid = 0;
            ++track_index;
            slot = session = 0;
            port.release_handle();
            return true;
        }

        ReportSignalStorePlaneRange range;
        if (!ReportSignalStoreFileCodec::plane_range(track, block_start(), 1,
                ReportSignalStoreLevel::Raw, range) || !range.length) {
            ++slot;
            return true;
        }

        paired = false;
        if (track.signal == ReportSignalId::InspiratoryDuration) {
            for (size_t i = 0; i < metadata.view.night.track_count; ++i) {
                metadata.view.track(i, ratio);
                if (ratio.signal != ReportSignalId::IeRatio || !ratio.valid_sample_count ||
                    ratio.sample_interval_ms != track.sample_interval_ms ||
                    ratio.grid_phase_ms != track.grid_phase_ms) continue;
                if (ReportSignalStoreFileCodec::plane_range(ratio, block_start(), 1,
                        ReportSignalStoreLevel::Raw, range) && range.length) { paired = true; break; }
            }
        }

        raw.reset();
        ratio_raw.reset();
        reading_ratio = false;
        phase = Phase::Read;
        return true;
    }

    bool read() {
        const auto &source = reading_ratio ? ratio : track;
        char path[AC_STORAGE_PATH_MAX];
        ReportSignalStorePlaneRange range;
        if (!report_signal_store_signal_path(source, ReportSignalStoreLevel::Raw, path, sizeof(path)) ||
            !ReportSignalStoreFileCodec::plane_range(source, block_start(), 1,
                ReportSignalStoreLevel::Raw, range)) {
            fail("session_statistics_range");
            return true;
        }

        StorageReadCommand command;
        command.path = path;
        command.offset = range.offset;
        command.length = range.length;
        command.generation = metadata.view.night.generation;
        command.lane = StorageReadLane::Report;
        command.retain_handle = true;
        const auto submitted = port.request_read(command);
        if (submitted.admission == OperationAdmission::Busy) return false;
        if (!submitted.accepted()) { fail("session_statistics_read_rejected"); return true; }

        expected = range.length;
        ticket = submitted.ticket;
        phase = Phase::Wait;
        return true;
    }

    bool receive() {
        if (ticket.valid()) {
            StorageReadCompletion completion;
            if (!port.take_completion(ticket, completion)) return false;
            ticket = {};
            prepared = completion.prepared;
            if (completion.outcome.disposition != OperationDisposition::Succeeded ||
                prepared.length != expected) {
                fail(completion.error[0] ? completion.error : "session_statistics_samples_unavailable");
                return true;
            }
        }

        const auto view = port.view_prepared(prepared);
        if (view.state == PreparedByteReadState::Retry) return false;
        if (!view.valid() || view.length != expected) {
            fail("session_statistics_short_read");
            return true;
        }

        auto bytes = LargeByteBuffer::copy_and_freeze(view.data, view.length);
        port.release_prepared(prepared);
        prepared = {};
        if (!bytes) { fail("session_statistics_alloc"); return true; }
        if (reading_ratio) ratio_raw = std::move(bytes);
        else raw = std::move(bytes);

        if (paired && !reading_ratio) {
            reading_ratio = true;
            phase = Phase::Read;
        } else {
            sample = 0;
            phase = Phase::Samples;
        }
        return true;
    }

    bool samples() {
        const size_t end = std::min(raw->size() / 2, sample + 512);
        const int64_t first = first_sample(track, block_start());
        for (; sample < end; ++sample) {
            const int64_t timestamp = first + sample * track.sample_interval_ms;
            while (session < sessions.size() && timestamp >= sessions[session].end_ms) ++session;
            if (session == sessions.size()) break;
            if (timestamp < sessions[session].start_ms) continue;

            const int16_t digital = static_cast<int16_t>(get_le16(raw->data() + sample * 2));
            if (digital == track.missing_value) continue;
            int32_t value = 0;
            if (!ReportSignalStoreFileCodec::physical_value(track, digital, value)) {
                fail("session_statistics_sample_invalid");
                return true;
            }

            if (!add(session, timestamp, value)) {
                fail("session_statistics_alloc");
                return true;
            }

            if (ratio_raw && value > 0 && sample * 2 + 2 <= ratio_raw->size()) {
                const int16_t digital_ratio = static_cast<int16_t>(get_le16(ratio_raw->data() + sample * 2));
                int32_t ratio_value = 0;
                if (digital_ratio == ratio.missing_value ||
                    !ReportSignalStoreFileCodec::physical_value(ratio, digital_ratio, ratio_value) ||
                    ratio_value <= 0) continue;
                const int64_t expiration = (int64_t(value) * 100000 + ratio_value / 2) / ratio_value;
                if (expiration <= INT32_MAX && !statistics.accept(
                        session, duration(session, timestamp), ReportSignalId::InspiratoryDuration,
                        expiration, true, timestamp < closed_before_ms)) {
                    fail("session_statistics_alloc");
                    return true;
                }
            }
        }

        if (sample == raw->size() / 2 || session == sessions.size()) {
            raw.reset();
            ratio_raw.reset();
            ++slot;
            phase = Phase::Select;
        }
        return true;
    }
};

ReportSessionStatisticsReader::ReportSessionStatisticsReader(StorageReadPort &port)
    : runtime_(LargeObject::create<Runtime>(port)) {}

ReportSessionStatisticsReader::~ReportSessionStatisticsReader() { LargeObject::destroy(runtime_); }

bool ReportSessionStatisticsReader::start(
    ReportSignalStoreMetadata metadata, std::shared_ptr<const NightCatalog> page) {
    if (!runtime_ || !metadata.metadata || active()) return false;
    auto &r = *runtime_;
    r.metadata = std::move(metadata);
    try {
        r.sessions.resize(r.metadata.view.night.session_count);
    } catch (const std::bad_alloc &) { return false; }
    for (size_t i = 0; i < r.sessions.size(); ++i) r.metadata.view.session(i, r.sessions[i]);
    r.closed_before_ms = 0;
    for (const auto &session : r.sessions) {
        r.closed_before_ms = std::max(r.closed_before_ms,
            session.end_ms - session.end_ms % REPORT_SIGNAL_STORE_BLOCK_MS);
    }

    // Let replay decide whether a missing catalog permits RAW recovery.
    r.page = std::move(page);
    r.phase = Runtime::Phase::Replay;
    return true;
}

bool ReportSessionStatisticsReader::start_append(
    ReportSignalStoreMetadata metadata, int64_t closed_before_ms,
    std::shared_ptr<const ReportReadPlan> resumed, ReportSourceProgressReader previous) {
    if (!start(std::move(metadata))) return false;
    runtime_->closed_before_ms = closed_before_ms;
    runtime_->resumed = std::move(resumed);
    runtime_->previous = std::move(previous);
    return true;
}

bool ReportSessionStatisticsReader::poll() try {
    if (!runtime_) return false;
    switch (runtime_->phase) {
        case Runtime::Phase::Replay: return runtime_->replay();
        case Runtime::Phase::Edf: return runtime_->read_edf();
        case Runtime::Phase::Select: return runtime_->select();
        case Runtime::Phase::Read: return runtime_->read();
        case Runtime::Phase::Wait: return runtime_->receive();
        case Runtime::Phase::Samples: return runtime_->samples();
        case Runtime::Phase::Done: return false;
    }
    return false;
} catch (const std::bad_alloc &) {
    runtime_->fail("session_statistics_alloc");
    return true;
}

bool ReportSessionStatisticsReader::active() const {
    return runtime_ && runtime_->phase != Runtime::Phase::Done;
}

const char *ReportSessionStatisticsReader::error() const {
    return runtime_ ? runtime_->error : "session_statistics_alloc";
}

StorageWritePayload ReportSessionStatisticsReader::take_completed() {
    return runtime_ && !active() ? std::move(runtime_->completed) : StorageWritePayload{};
}

}  // namespace aircannect
