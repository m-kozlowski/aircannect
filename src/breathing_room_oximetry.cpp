#include "breathing_room_sync_engine.h"

#include <algorithm>
#include <ctime>

#include "debug_log.h"
#include "export_upload_reader.h"
#include "oximetry_archive.h"
#include "utc_time.h"

namespace aircannect {
namespace {

using Outcome = CloudBatch::Outcome;

// ViHealth uses wall-clock seconds and a numeric date. Keep the last
// observation in a second, leaving gaps for the receiver to interpret.
class RecordingCsv {
public:
    RecordingCsv(StorageStreamReader &stream, const BackgroundOperationControl &op, int16_t offset)
        : stream_(stream), op_(op), offset_seconds_(offset * 60) {}

    bool measure(ExportUpload &part) {
        bytes_ = LargeByteBuffer::allocate(4096);
        if (!bytes_) {
            strcpy(error_, "csv_buffer_alloc");
            return false;
        }
        while (next()) part.size += length_;
        if (!complete_) return false;

        pos_ = end_ = sent_ = length_ = 0;
        second_ = 0;
        columns_ = complete_ = false;
        part.name = name_;
        part.read = read;
        part.ctx = this;
        return true;
    }

    const char *error() const { return error_; }

private:
    bool line() {
        size_t used = 0;
        while (pos_ < end_ || stream_.offset() < stream_.size()) {
            if (pos_ == end_) {
                end_ = std::min<uint64_t>(bytes_->size(), stream_.size() - stream_.offset());
                pos_ = 0;
                if (!stream_.read_exact(bytes_->data(), end_, op_, error_, sizeof(error_))) return false;
            }

            const auto *start = bytes_->data() + pos_;
            const auto *nl = static_cast<const uint8_t *>(memchr(start, '\n', end_ - pos_));
            const size_t count = nl ? size_t(nl - start) + 1 : end_ - pos_;
            if (used + count >= sizeof(row_)) return false;
            memcpy(row_ + used, start, count);
            pos_ += count;
            used += count;
            if (!nl) continue;

            if (used < 2 || row_[used - 2] != '\r') return false;
            row_[used] = 0;
            if (columns_) row_[used - 2] = 0;
            return true;
        }

        complete_ = !used && second_;
        return false;
    }

    bool next() {
        if (complete_) return false;
        sent_ = 0;
        if (!columns_) {
            if (!line() || strcmp(row_, OximetryCsv::Columns)) return false;
            columns_ = true;
            static constexpr char header[] = "Time,Oxygen Level,Pulse Rate,Motion\r\n";
            length_ = sizeof(header) - 1;
            memcpy(out_, header, length_);
            return true;
        }

        while (line()) {
            char *fields[8];
            int64_t ms;
            if (!OximetryCsv::split_row(row_, fields) || !parse_utc_iso8601_ms(fields[6], ms)) return false;

            const time_t second = ms / 1000 + offset_seconds_;
            if (second < second_) return false;
            const bool emit = second_ && second_ != second;
            if (emit) take_pending();

            tm local{};
            char time[24];
            if (!gmtime_r(&second, &local) ||
                !strftime(time, sizeof(time), "%H:%M:%S %d/%m/%Y", &local)) return false;
            if (!second_ && !strftime(name_, sizeof(name_), "%Y%m%d%H%M%S.csv", &local)) return false;

            const int size = snprintf(pending_, sizeof(pending_), "%s,%s,%s,%s\r\n",
                                      time, fields[1], fields[2], fields[3]);
            if (size <= 0 || size_t(size) >= sizeof(pending_)) return false;
            second_ = second;
            pending_size_ = size;
            if (emit) return true;
        }
        if (!complete_) return false;
        take_pending();
        return true;
    }

    void take_pending() {
        length_ = pending_size_;
        memcpy(out_, pending_, length_);
    }

    static bool read(void *ctx, uint8_t *out, size_t wanted, size_t &got) {
        auto &csv = *static_cast<RecordingCsv *>(ctx);
        got = 0;
        while (got < wanted) {
            if (csv.sent_ == csv.length_ && !csv.next()) return false;
            const size_t n = std::min(wanted - got, csv.length_ - csv.sent_);
            memcpy(out + got, csv.out_ + csv.sent_, n);
            csv.sent_ += n;
            got += n;
        }
        return true;
    }

    StorageStreamReader &stream_;
    const BackgroundOperationControl &op_;
    int32_t offset_seconds_;
    std::unique_ptr<LargeByteBuffer> bytes_;
    size_t pos_ = 0, end_ = 0;
    char row_[OximetryCsv::MaxRow]{};
    char error_[AC_STORAGE_ERROR_MAX]{};
    bool columns_ = false, complete_ = false;

    time_t second_ = 0;
    char name_[19]{};
    char out_[OximetryCsv::MaxRow]{}, pending_[OximetryCsv::MaxRow]{};
    size_t sent_ = 0, length_ = 0, pending_size_ = 0;
};

}  // namespace

ExportStep BreathingRoomSyncEngine::stop_recordings() {
    // A Free account can still upload CPAP nights. Leave unattempted
    // recordings eligible after a preference change or an account check.
    auto &files = journal_.batch.files;
    files.erase(std::remove_if(files.begin(), files.end(), [](const CloudBatch::File &file) {
        return file.outcome == Outcome::Pending;
    }), files.end());

    return files.empty() ? next(Work::Remove) : finish();
}

ExportStep BreathingRoomSyncEngine::upload_recording() {
    auto &batch = journal_.batch;
    if (cursor_ == batch.files.size()) return finish();
    if (!status_.oximetry_generation) return stop_recordings();

    auto &file = batch.files[cursor_];
    auto op = operation();
    op.timeout_ms += std::min<uint64_t>(600000, (file.size - file.offset) * 1000 / 8192);

    StorageStreamReader stream;
    configure_stream(stream, file);
    if (!stream.open(op, error_, sizeof(error_))) return fail(error_);

    ExportUpload part;
    ExportUploadReader raw(stream, op);
    RecordingCsv csv(stream, op, file.offset_minutes);
    if (file.offset) {
        // Measure with the same converter used to supply Content-Length.
        if (!csv.measure(part)) {
            if (*csv.error()) return fail(csv.error());
            file.reason = "invalid_oximetry_csv";
        } else if (!stream.restart(op, error_, sizeof(error_))) return fail(error_);
    } else {
        part.name = storage_basename_from_path(batch.path(file));
        part.size = stream.size();
        part.read = ExportUploadReader::read_callback;
        part.ctx = &raw;
    }

    if (part.size > CloudBatch::BreathingRoomRecordingLimit) file.reason = "file_too_large";
    if (file.reason.empty() && !client_.upload_oximetry(config_.key, part, file.reason, op)) {
        if (*csv.error()) return fail(csv.error());
        if (strcmp(client_.last_error(), "http_402")) return remote_failure();

        Log::logf(CAT_EXPORT, LOG_WARN, "[BR] oximetry requires Premium\n");
        status_.oximetry_requires_premium = true;
        status_.oximetry_generation = 0;
        status_.oximetry_deadline = 0;
        return stop_recordings();
    }

    stream.close(stream.offset() == stream.size());
    file.outcome = file.reason.empty() ? Outcome::Stored : Outcome::Rejected;
    Log::logf(CAT_EXPORT, LOG_INFO, "[BR] oximetry day=%s name=%s result=%s\n",
              batch.day, part.name ? part.name : batch.name(file),
              file.reason.empty() ? "accepted" : "rejected");

    ++cursor_;
    journal_.phase = CloudImport::Phase::Receiving;
    return checkpoint(Work::Upload);
}

}  // namespace aircannect
