#include "report_edf_window.h"

#include <algorithm>
#include <cstring>

#include "large_allocator.h"
#include "little_endian.h"
#include "report_build_checkpoint.h"

namespace aircannect {
namespace {

constexpr char WindowHeader[] = "ACEWIN01";
constexpr size_t SpanHeaderBytes = 12;
constexpr size_t RingBytes = 16 * 1024;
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
        // Pointer identity also distinguishes in-place publications that
        // alternate checkpoint slots without changing the generation.
        if (publication_.metadata().metadata == metadata_.metadata) {
            output_->cache_hit_ = true;
        } else {
            if (publication_.metadata().metadata) {
                publication_ = {};
                sources_.reset();
            }
            if (!sources_) return load_sources(port);
            return load_checkpoint(port, now_ms);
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
    if (status.state != ReportExecutorState::Complete || emitted_ != output_->size_) {
        return finish(State::Failed);
    }
    return finish(State::Ready);
} catch (const std::bad_alloc &) {
    return finish(State::Failed);
}

bool ReportEdfWindowService::load_sources(StorageReadPort &port) {
    const auto &night = metadata_.view.night;
    const auto &row = *page_->find(night.sleep_day);
    if (!row.sources_external) {
        sources_ = page_;
        return true;
    }

    if (!source_loader_.active()) {
        if (!source_loader_.begin(port)) return finish(State::Failed);
        const auto result = source_loader_.request_load_night(row, night.generation, StorageReadLane::Report);
        if (result == OperationAdmission::Busy) return false;
        if (result != OperationAdmission::Accepted) return finish(State::Failed);
        return true;
    }

    const bool worked = source_loader_.poll();
    if (source_loader_.active()) return worked;
    if (source_loader_.status().state != NightCatalogStoreState::Ready) {
        return finish(source_loader_.status().unusable_sources() ? State::Unavailable : State::Failed);
    }

    sources_ = source_loader_.take_snapshot();
    const auto *loaded = sources_ ? sources_->find(night.sleep_day) : nullptr;
    if (!loaded || loaded->source_revision != row.source_revision ||
        loaded->source_flags != row.source_flags) return finish(State::Unavailable);
    return true;
}

bool ReportEdfWindowService::load_checkpoint(StorageReadPort &port, uint32_t now_ms) {
    if (!checkpoint_loader_.status().active()) {
        const auto &night = metadata_.view.night;
        char path[AC_STORAGE_PATH_MAX];
        if (!report_build_checkpoint_path(night.sleep_day, night.generation,
                                          night.checkpoint_slot, path, sizeof(path))) {
            return finish(State::Unavailable);
        }

        checkpoint_loader_.begin(port);
        const auto result = checkpoint_loader_.start(
            path, ReportBuildCheckpointCodec::MaxBytes, night.generation, StorageReadLane::Report, true);

        if (result == OperationAdmission::Busy) return false;
        if (result != OperationAdmission::Accepted) return finish(State::Failed);
        return true;
    }

    const bool worked = checkpoint_loader_.poll();
    if (checkpoint_loader_.status().active()) return worked;

    if (checkpoint_loader_.status().state == StorageBoundedFileLoadState::Missing) {
        return finish(State::Unavailable);
    }
    const auto bytes = checkpoint_loader_.take_completed();
    if (!bytes) return finish(State::Failed);

    ReportBuildCheckpointView checkpoint;
    if (!ReportBuildCheckpointCodec::decode(bytes->data(), bytes->size(), checkpoint)) {
        return finish(State::Unavailable);
    }
    const auto status = publication_.open(metadata_, checkpoint);
    if (status == ReportPlanStatus::AllocationFailed) return finish(State::Failed);
    if (status != ReportPlanStatus::Ready) return finish(State::Unavailable);

    started_ms_ = now_ms;
    return start(port);
}

bool ReportEdfWindowService::start(StorageReadPort &port) {
    const auto plan = ReportPlanner::published_edf(
        publication_, sources_, request_.range, request_.tracks, request_.track_count);

    if (plan.status == ReportPlanStatus::AllocationFailed) return finish(State::Failed);
    if (!plan.ready() || !measure(*plan.plan)) return finish(State::Unavailable);
    for (size_t i = 0; i < request_.track_count; ++i) {
        if (!metadata_.view.track(request_.tracks[i], tracks_[i])) return finish(State::Unavailable);
    }

    output_->bytes_ = LargeByteBuffer::allocate_shared(RingBytes);
    if (!output_->bytes_) return finish(State::Failed);
    output_->transfer.bind(output_->bytes_->data(), RingBytes);
    if (!emit(WindowHeader, sizeof(WindowHeader) - 1)) return finish(State::Failed);

    executor_.begin(port);
    if (executor_.start(plan.plan, *this, metadata_.view.night.generation) != OperationAdmission::Accepted) {
        return finish(State::Failed);
    }
    return true;
}

bool ReportEdfWindowService::finish(State state) {
    executor_.reset();
    checkpoint_loader_.reset();
    source_loader_.cancel();
    if (!publication_.metadata().metadata) {
        publication_ = {};
        sources_.reset();
    }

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
    publication_ = {};
    sources_.reset();
}

// Content-Length counts only spans with at least one sample. Both bounds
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
            record_bytes += SpanHeaderBytes + samples * 2;
        }
        record_bytes_ = std::max(record_bytes_, record_bytes);
    }

    output_->size_ = bytes;
    return record_bytes_ <= RingBytes - (sizeof(WindowHeader) - 1);
}

bool ReportEdfWindowService::ready(bool *progressed) {
    if (progressed) *progressed = false;
    return output_->transfer.writable() >= record_bytes_;
}

bool ReportEdfWindowService::emit(const void *src, size_t length) {
    if (length > output_->size_ - emitted_) return false;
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
        emitted_ += n;
    }
    return true;
}

bool ReportEdfWindowService::accept_series_span(
    uint16_t, const ReportSeriesDescriptor &series, const EdfReportSeriesSpan &span) {
    const auto format = ReportSignalStoreTrack::format_for(series, &span.scale, span.record_start_ms);
    size_t i = 0;
    while (i < request_.track_count && !tracks_[i].same_format(format)) ++i;
    if (i == request_.track_count) return false;

    uint8_t header[SpanHeaderBytes];
    LittleEndian::put_le32(header, request_.tracks[i]);
    LittleEndian::put_le32(header + 4, span.timestamp_at(0) - request_.range.start_ms);
    LittleEndian::put_le32(header + 8, span.sample_count);
    if (!emit(header, sizeof(header))) return false;

    uint8_t missing[2];
    LittleEndian::put_le16(missing, format.missing_value);
    size_t copied = 0;
    for (size_t j = 0; j < span.sample_count; ++j) {
        if (!span.missing_at(j)) continue;
        if (!emit(span.data + 2 * copied, 2 * (j - copied)) || !emit(missing, sizeof(missing))) return false;
        copied = j + 1;
    }
    return emit(span.data + 2 * copied, 2 * (span.sample_count - copied));
}

bool ReportEdfWindowService::end_record() {
    if (output_->state() == State::Preparing && emitted_ > sizeof(WindowHeader) - 1) {
        output_->state_.store(State::Ready);
    }
    return true;
}

}  // namespace aircannect
