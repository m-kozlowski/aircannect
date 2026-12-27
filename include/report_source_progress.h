#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>
#include <vector>

#include "edf_report_catalog.h"
#include "large_allocator.h"
#include "large_byte_buffer.h"
#include "report_sources.h"

namespace aircannect {

enum class ReportSourceProgressStorage : uint8_t {
    Edf = 1,
    Fallback = 2,
};

struct ReportSourceProgressEntry {
    const char *path = nullptr;
    uint16_t path_length = 0;
    ReportSourceProgressStorage storage = ReportSourceProgressStorage::Edf;

    ReportSeriesDescriptor series;
    EdfSignalScale scale;
    uint32_t samples_per_record = 0;
    uint32_t byte_offset_in_record = 0;
    int64_t session_start_ms = 0;
    int64_t mapping_start_ms = 0;
    int64_t full_end_ms = 0;
    int64_t cursor_ms = 0;

    int64_t file_start_ms = 0;
    uint32_t file_header_size = 0;
    uint32_t file_record_size = 0;
    uint32_t file_record_duration_ms = 0;

    uint32_t fallback_payload_schema = 0;
    int64_t fallback_coverage_start_ms = 0;

    // Only the resumed plan needs the previous extent. Never serialized.
    int64_t append_from_ms = 0;
};

class ReportSourceProgressReader {
public:
    // Validate the full checkpoint, retaining only requested signals.
    bool open(const uint8_t *data, size_t length, uint32_t signal_mask = UINT32_MAX);
    bool allocation_failed() const { return allocation_failed_; }

    size_t count() const { return entries_.size(); }
    const ReportSourceProgressEntry *data() const { return entries_.data(); }
    bool entry(size_t index, ReportSourceProgressEntry &out) const;

private:
    // Decoded fields are owned here; paths borrow the immutable input buffer.
    std::vector<ReportSourceProgressEntry,
                LargeAllocator<ReportSourceProgressEntry>> entries_;
    bool allocation_failed_ = false;
};

std::shared_ptr<const LargeByteBuffer> encode_report_source_progress(
    const ReportSourceProgressEntry *entries,
    size_t count);

}  // namespace aircannect
