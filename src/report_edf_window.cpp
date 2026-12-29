#include "report_edf_window.h"

#include <algorithm>
#include <cstring>

#include "edf_bytes.h"
#include "large_allocator.h"
#include "little_endian.h"
#include "report_delta8.h"

namespace aircannect {
namespace {

constexpr char WindowHeader[] = "ACEWIN01";
constexpr char DeltaHeader[] = "ACEWIN02";
constexpr char DeltaRleHeader[] = "ACEWIN03";
constexpr size_t SpanHeaderBytes = 12;
constexpr size_t RingBytes = 16 * 1024;
constexpr size_t EncodedReadBatch = 4 * 1024;
constexpr uint32_t ConsumerTimeoutMs = 60000;

}  // namespace

OperationAdmission ReportEdfWindowService::submit(
    const ReportSignalStoreMetadata &metadata,
    std::shared_ptr<const NightCatalog> page,
    const ReportEdfWindowRequest &request,
    std::shared_ptr<ReportEdfWindow> &out) {
    if (busy()) return OperationAdmission::Busy;
    const auto &night = metadata.view.night;
    const auto *row = page ? page->find(night.sleep_day) : nullptr;
    if (!row || row->source_revision != night.source_revision ||
        !metadata.metadata || !night.checkpoint_slot || !request.range.valid() ||
        (request.packed_bytes && (request.track_count != 1 || request.encoded())) ||
        !request.track_count || request.track_count > request.MaxTracks) {
        return OperationAdmission::Rejected;
    }

    try {
        out = std::allocate_shared<ReportEdfWindow>(LargeAllocator<ReportEdfWindow>{});
    } catch (const std::bad_alloc &) {
        return OperationAdmission::Rejected;
    }

    request_ = request;
    metadata_ = metadata;
    page_ = std::move(page);
    output_ = out;
    busy_.store(true);
    return OperationAdmission::Accepted;
}

bool ReportEdfWindowService::poll(StorageReadPort &port, uint32_t now_ms) try {
    if (!busy()) return false;
    auto &transfer = output_->transfer;
    if (transfer.consumer_closed() || transfer.cancel_requested()) return finish(State::Failed);

    if (executor_.status().state == ReportExecutorState::Idle) {
        output_->cache_hit_ = loader_.matches(metadata_);
        if (!output_->cache_hit_) {
            using Result = ReportPublishedEdfLoader::Result;
            switch (loader_.poll(port, metadata_, page_)) {
                case Result::Waiting: return false;
                case Result::Progress: return true;
                case Result::Failed: return finish(State::Failed);
                case Result::Unavailable: return finish(State::Unavailable);
                case Result::Ready: break;
            }
        }

        started_ms_ = now_ms;
        return start(port);
    }

    const uint32_t last = transfer.consumer_attached() ? transfer.consumer_activity_ms() : started_ms_;
    if (static_cast<int32_t>(now_ms - last) >= static_cast<int32_t>(ConsumerTimeoutMs)) {
        return finish(State::Failed);
    }

    const bool worked = executor_.poll(16);
    const auto status = executor_.status();
    if (status.active()) return worked;
    if (status.state != ReportExecutorState::Complete) return finish(State::Failed);

    if (packed_plan_ && emitted_ < output_->size_) {
        const auto before = emitted_;
        if (!pad_to(output_->size_)) return finish(State::Failed);
        if (emitted_ < output_->size_) return worked || emitted_ != before;
    }
    return finish(emitted_ == output_->size_ ? State::Ready : State::Failed);
} catch (const std::bad_alloc &) {
    return finish(State::Failed);
}

bool ReportEdfWindowService::start(StorageReadPort &port) {
    const auto plan = ReportPlanner::published_edf(
        loader_.publication(), loader_.sources(), request_.range,
        request_.tracks, request_.track_count);

    if (plan.status == ReportPlanStatus::AllocationFailed) return finish(State::Failed);
    if (!plan.ready() || !measure(*plan.plan)) return finish(State::Unavailable);
    for (size_t i = 0; i < request_.track_count; ++i) {
        if (!metadata_.view.track(request_.tracks[i], tracks_[i])) return finish(State::Unavailable);
    }

    output_->bytes_ = LargeByteBuffer::allocate_shared(RingBytes);
    if (!output_->bytes_) return finish(State::Failed);

    // Never wait for more bytes than ready() can leave in the ring
    // while still admitting a whole worst-case record.
    const size_t batch = request_.encoded() ? std::min(EncodedReadBatch, RingBytes - record_bytes_) : 1;
    output_->transfer.bind(output_->bytes_->data(), RingBytes, batch);

    if (request_.packed_bytes) {
        packed_plan_ = plan.plan;
    } else {
        using Encoding = ReportEdfWindowRequest::Encoding;
        const char *header = WindowHeader;
        if (request_.encoding == Encoding::Delta8) header = DeltaHeader;
        if (request_.encoding == Encoding::Delta8Rle) header = DeltaRleHeader;
        if (!emit(header, sizeof(WindowHeader) - 1)) return finish(State::Failed);
    }

    executor_.begin(port);
    if (executor_.start(plan.plan, *this, metadata_.view.night.generation) != OperationAdmission::Accepted) {
        return finish(State::Failed);
    }
    return true;
}

bool ReportEdfWindowService::finish(State state) {
    executor_.reset();
    packed_plan_.reset();
    loader_.cancel();

    output_->state_.store(state);
    output_->transfer.mark_producer_done();
    output_.reset();
    page_.reset();
    metadata_ = {};
    emitted_ = 0;
    busy_.store(false);
    return true;
}

void ReportEdfWindowService::forget_media() {
    if (busy()) finish(State::Stale);
    loader_.clear();
}

// Count decoded bytes even for chunked delta8. Both bounds
// round up on the EDF grid because the requested end is exclusive.
bool ReportEdfWindowService::measure(const ReportReadPlan &plan) {
    size_t bytes = sizeof(WindowHeader) - 1;
    record_bytes_ = 0;
    for (size_t i = 0; i < plan.operation_count(); ++i) {
        const auto &op = *plan.operation(i);
        const auto &file = *plan.source_file(op);
        const int64_t start = file.record_start_ms + int64_t(op.first_record) * file.record_duration_ms;
        const NightCatalogTimeRange records{start, start + int64_t(op.record_count) * file.record_duration_ms};

        size_t count = 0;
        const auto *mappings = plan.mappings(op, count);
        size_t record_bytes = 0;
        for (size_t m = 0; m < count; ++m) {
            const auto &mapping = mappings[m];
            const auto range = night_catalog_intersection(records, mapping.output_window);
            if (!range.valid()) continue;

            const size_t samples = mapping.layout.samples_per_record;
            const size_t first = (range.start_ms - start + 39) / 40;
            const size_t end = (range.end_ms - start + 39) / 40;
            if (first == end) continue;

            const size_t spans = 1 + (end - 1) / samples - first / samples;
            bytes += spans * SpanHeaderBytes + (end - first) * 2;
            // Admit a complete record even if every delta needs an escape.
            record_bytes += SpanHeaderBytes + samples * (request_.encoded() ? 3 : 2);
        }
        record_bytes_ = std::max(record_bytes_, record_bytes);
    }

    output_->size_ = request_.packed_bytes ? request_.packed_bytes : bytes;
    return record_bytes_ <= RingBytes - (sizeof(WindowHeader) - 1);
}

bool ReportEdfWindowService::ready(bool *progressed) {
    if (progressed) *progressed = false;
    if (packed_plan_) {
        // A leading gap can exceed the ring. Drain it under backpressure
        // before admitting the next whole record, including its own gaps.
        const auto status = executor_.status();
        const auto &op = *packed_plan_->operation(status.operation_index);
        const auto &file = *packed_plan_->source_file(op);
        const auto start = file.record_start_ms +
            int64_t(op.first_record + status.record_index) * file.record_duration_ms;
        const auto offset = packed_offset(start);
        const auto before = emitted_;
        if (emitted_ < offset) {
            if (!pad_to(offset)) {
                output_->transfer.request_cancel();
                return false;
            }
            if (progressed) *progressed = emitted_ != before;
            if (emitted_ < offset) return false;
        }
    }

    return output_->transfer.writable() >= record_bytes_;
}

// part=signal omits whole absent quarters and keeps every position in a
// present one. Count only cells strictly before the timestamp.
size_t ReportEdfWindowService::packed_offset(int64_t timestamp) const {
    const auto &track = tracks_[0];
    size_t cells = 0;
    const int64_t end = std::min(request_.range.end_ms, timestamp);
    for (auto block = request_.range.start_ms; block < end; block += REPORT_SIGNAL_STORE_BLOCK_MS) {
        const size_t slot = (block - track.first_block_start_ms) / REPORT_SIGNAL_STORE_BLOCK_MS;
        if (!track.block_present(slot)) continue;

        const auto ms = std::min<int64_t>(REPORT_SIGNAL_STORE_BLOCK_MS, end - block);
        cells += (ms + 39 - track.grid_phase_ms) / 40;
    }
    return cells * 2;
}

bool ReportEdfWindowService::pad_to(size_t offset) {
    if (offset > output_->size_) return false;
    auto &transfer = output_->transfer;
    while (emitted_ < offset) {
        size_t available = 0;
        auto *dst = transfer.write_span(available);
        const auto words = std::min(available, offset - emitted_) / 2;
        if (!words) break;

        for (size_t i = 0; i < words; ++i) {
            LittleEndian::put_le16(dst + 2 * i, tracks_[0].missing_value);
        }
        if (!transfer.commit_write(words * 2)) return false;
        emitted_ += words * 2;
        output_->state_.store(State::Ready);
    }
    return true;
}

bool ReportEdfWindowService::pack(const EdfReportSeriesSpan &span) {
    // An EDF record can cross from an empty quarter into a present one.
    for (size_t i = 0; i < span.sample_count;) {
        const auto start = span.timestamp_at(i);
        const auto slot = (start - tracks_[0].first_block_start_ms) / REPORT_SIGNAL_STORE_BLOCK_MS;
        const auto slot_end = tracks_[0].first_block_start_ms +
            (slot + 1) * REPORT_SIGNAL_STORE_BLOCK_MS;
        const auto end = std::min<size_t>(span.sample_count, i + (slot_end - start + 39) / 40);

        if (tracks_[0].block_present(slot)) {
            const auto offset = packed_offset(start);
            if (!pad_to(offset) || emitted_ != offset ||
                !emit_words(span, i, end, tracks_[0].missing_value)) return false;
        }
        i = end;
    }
    return true;
}

bool ReportEdfWindowService::emit(const void *src, size_t length, size_t decoded_bytes) {
    if (!decoded_bytes) decoded_bytes = length;
    if (decoded_bytes > output_->size_ - emitted_) return false;
    const auto *data = static_cast<const uint8_t *>(src);
    while (length) {
        size_t available = 0;
        auto *dst = output_->transfer.write_span(available);
        if (!dst || !available) return false;

        const auto n = std::min(length, available);
        memcpy(dst, data, n);
        if (!output_->transfer.commit_write(n)) return false;
        length -= n;
        data += n;
    }
    emitted_ += decoded_bytes;
    return true;
}

bool ReportEdfWindowService::accept_series_span(
    uint16_t, const ReportSeriesDescriptor &series, const EdfReportSeriesSpan &span) {
    const auto format = ReportSignalStoreTrack::format_for(series, &span.scale, span.record_start_ms);
    size_t i = 0;
    while (i < request_.track_count && !tracks_[i].same_format(format)) ++i;
    if (i == request_.track_count) return false;
    if (packed_plan_) return pack(span);

    uint8_t header[SpanHeaderBytes];
    LittleEndian::put_le32(header, request_.tracks[i]);
    LittleEndian::put_le32(header + 4, span.timestamp_at(0) - request_.range.start_ms);
    LittleEndian::put_le32(header + 8, span.sample_count);
    if (!emit(header, sizeof(header))) return false;
    if (request_.encoded()) return emit_delta8(span, format.missing_value);
    return emit_words(span, 0, span.sample_count, format.missing_value);
}

bool ReportEdfWindowService::emit_delta8(const EdfReportSeriesSpan &span, int16_t marker) {
    const bool replace_missing = edf_digital_sample_is_missing(span.scale, -1);
    ReportDelta8::Encoder encoder(request_.encoding == ReportEdfWindowRequest::Encoding::Delta8Rle);
    uint8_t bytes[256];

    for (size_t i = 0; i < span.sample_count;) {
        const size_t first = i;
        size_t used = 0;
        for (; i < span.sample_count && used + encoder.MaxStepBytes <= sizeof(bytes); ++i) {
            const auto word = edf_read_i16_le_sample(span.data, i);
            const uint16_t value = replace_missing && word == -1 ? marker : word;
            used += encoder.put(bytes + used, value);
        }

        if (i == span.sample_count) used += encoder.flush(bytes + used);
        if (!emit(bytes, used, (i - first) * 2)) return false;
    }
    return true;
}

bool ReportEdfWindowService::emit_words(const EdfReportSeriesSpan &span, size_t begin,
                                        size_t end, int16_t marker) {
    if (!edf_digital_sample_is_missing(span.scale, -1)) {
        return emit(span.data + 2 * begin, 2 * (end - begin));
    }

    uint8_t missing[2];
    LittleEndian::put_le16(missing, marker);
    size_t copied = begin;
    for (size_t j = begin; j < end; ++j) {
        if (edf_read_i16_le_sample(span.data, j) != -1) continue;
        if (!emit(span.data + 2 * copied, 2 * (j - copied)) || !emit(missing, sizeof(missing))) return false;
        copied = j + 1;
    }
    return emit(span.data + 2 * copied, 2 * (end - copied));
}

bool ReportEdfWindowService::end_record() {
    if (output_->state() == State::Preparing && emitted_ > (packed_plan_ ? 0 : sizeof(WindowHeader) - 1)) {
        output_->state_.store(State::Ready);
    }
    return true;
}

}  // namespace aircannect
