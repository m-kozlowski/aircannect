#pragma once

#include "report_signal_store.h"
#include "storage_bounded_file_loader.h"
#include "storage_range_write_port.h"

namespace aircannect {

// Seed the inactive LOD bank before overwriting a published quarter. The store owns
// the final close of retained range writes and publication of the new bank.
class ReportLodCopy {
public:
    ~ReportLodCopy() { reset(); }

    bool start(StorageReadPort &reads, StorageRangeWritePort &writes,
               const ReportSignalStoreTrack &published, uint32_t generation,
               StorageAtomicWriteLane lane);
    bool poll();
    void reset();

    bool active() const { return writes_ != nullptr; }
    size_t bytes_written() const { return written_; }
    const char *error() const { return error_; }
    OperationTicket storage_wait() const {
        return ticket_.valid() ? ticket_ : loader_.storage_wait();
    }

private:
    bool next_plane();
    bool read_chunk();
    bool write_chunk();
    void stop(const char *error);

    ReportSignalStoreTrack track_;
    ReportSignalStoreLevel level_ = ReportSignalStoreLevel::Raw;
    char source_[AC_STORAGE_PATH_MAX] = {};
    char target_[AC_STORAGE_PATH_MAX] = {};
    size_t size_ = 0;
    size_t offset_ = 0;
    size_t limit_ = 0;
    size_t written_ = 0;

    StorageBoundedFileLoader loader_;
    std::shared_ptr<const LargeByteBuffer> chunk_;
    StorageRangeWritePort *writes_ = nullptr;
    OperationTicket ticket_;
    uint32_t generation_ = 0;
    StorageAtomicWriteLane lane_ = StorageAtomicWriteLane::Maintenance;
    char error_[AC_STORAGE_ERROR_MAX] = {};
};

}  // namespace aircannect
