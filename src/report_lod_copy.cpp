#include "report_lod_copy.h"

#include <algorithm>
#include <cstring>

#include "memory_manager.h"
#include "string_util.h"

namespace aircannect {

bool ReportLodCopy::start(
    StorageReadPort &reads, StorageRangeWritePort &writes,
    const ReportSignalStoreTrack &published, uint32_t generation,
    StorageAtomicWriteLane lane) {
    if (active()) return false;

    track_ = published;
    level_ = ReportSignalStoreLevel::Raw;
    // The prepared read and its destination overlap during the copy.
    limit_ = Memory::buffer_budget(64 * 1024, 8 * 1024);
    written_ = 0;
    loader_.begin(reads);
    writes_ = &writes;
    generation_ = generation;
    lane_ = lane;
    error_[0] = '\0';
    return next_plane();
}

bool ReportLodCopy::next_plane() {
    while (level_ != ReportSignalStoreLevel::TenSeconds) {
        level_ = level_ == ReportSignalStoreLevel::Raw
            ? ReportSignalStoreLevel::OneSecond : ReportSignalStoreLevel::TenSeconds;
        if (!track_.has_level(level_)) continue;

        // Only the prefix described by the committed metadata is published.
        // A longer physical file can contain an abandoned append.
        auto target = track_;
        target.lod_bank ^= 1;
        if (!ReportSignalStoreFileCodec::file_size(track_, level_, size_) ||
            !report_signal_store_signal_path(track_, level_, source_, sizeof(source_)) ||
            !report_signal_store_signal_path(target, level_, target_, sizeof(target_)) ||
            std::strcmp(source_, target_) == 0) {
            stop("report_lod_copy_layout_invalid");
            return false;
        }

        offset_ = 0;
        return true;
    }

    writes_ = nullptr;
    return true;
}

bool ReportLodCopy::read_chunk() {
    const size_t length = std::min(limit_, size_ - offset_);
    if (!loader_.status().active()) {
        const auto lane = lane_ == StorageAtomicWriteLane::Foreground
            ? StorageReadLane::Foreground : StorageReadLane::Maintenance;
        const auto result = loader_.start(source_, length, generation_, lane, false, offset_);
        if (result != OperationAdmission::Accepted) {
            stop("report_lod_copy_read_rejected");
            return true;
        }
    }

    const bool worked = loader_.poll();
    if (loader_.status().active()) return worked;

    chunk_ = loader_.take_completed();
    if (!chunk_ || chunk_->size() != length) {
        const char *reason = loader_.status().error;
        stop(*reason ? reason : "report_lod_copy_read_short");
    }
    return true;
}

bool ReportLodCopy::write_chunk() {
    if (!ticket_.valid()) {
        StorageRangeWriteCommand command;
        command.path = target_;
        command.bytes = chunk_;
        command.offset = offset_;
        command.truncate = !offset_;
        command.retain_handle = true;
        command.lane = lane_;
        command.generation = generation_;

        const auto submitted = writes_->request_write(command);
        if (submitted.admission == OperationAdmission::Busy) return false;
        if (!submitted.accepted()) stop("report_lod_copy_write_rejected");
        else ticket_ = submitted.ticket;
        return true;
    }

    StorageRangeWriteCompletion completion;
    if (!writes_->take_completion(ticket_, completion)) return false;
    ticket_ = {};
    if (completion.outcome.disposition != OperationDisposition::Succeeded ||
        completion.bytes_written != chunk_->size()) {
        stop(completion.error[0] ? completion.error : "report_lod_copy_write_failed");
        return true;
    }

    offset_ += chunk_->size();
    written_ += completion.bytes_written;
    chunk_.reset();
    if (offset_ == size_) next_plane();
    return true;
}

bool ReportLodCopy::poll() try {
    if (!active()) return false;
    return chunk_ ? write_chunk() : read_chunk();
} catch (const std::bad_alloc &) {
    stop("report_lod_copy_alloc");
    return true;
}

void ReportLodCopy::stop(const char *error) {
    copy_cstr(error_, sizeof(error_), error);
    loader_.reset();
    if (ticket_.valid()) writes_->abandon(ticket_);
    ticket_ = {};
    chunk_.reset();
    if (writes_) writes_->release_handles();
    writes_ = nullptr;
}

void ReportLodCopy::reset() {
    stop("");
}

}  // namespace aircannect
