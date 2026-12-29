#pragma once

#include <memory>
#include <stdint.h>

#include "report_signal_store.h"
#include "storage_atomic_write_port.h"
#include "storage_range_write_port.h"
#include "storage_read_port.h"

namespace aircannect {

enum class ReportSignalStoreState : uint8_t {
    Idle,
    WritingBlock,
    PublishingMetadata,
    Ready,
    Failed,
    Cancelled,
};

struct ReportSignalStoreStatus {
    ReportSignalStoreState state = ReportSignalStoreState::Idle;
    SleepDayId sleep_day;
    size_t signal_index = 0;
    size_t signal_count = 0;
    uint64_t bytes_written = 0;
    char error[AC_STORAGE_ERROR_MAX] = {};

    bool active() const;
    bool terminal() const;
};

// Owned by one builder track across all of its flushes. Existing pages
// remain reserved until night.meta publishes the staged index.
struct ReportTrackPublication {
    ReportSignalStoreTrack published;
    ReportSamplePresence index;
    uint8_t pending_replay[REPORT_SIGNAL_STORE_BLOCK_BITMAP_BYTES] = {};
    bool direct_edf = false;

    // Shared by the indexed tracks of this append. The builder owns it.
    ReportSignalStoreMetadata *recovery = nullptr;
    ReportSignalStoreNightCodec::RewriteTrack rewrite;

    uint16_t allocate_page(size_t slot) const;
};

class ReportSignalStoreService {
public:
    static constexpr size_t MaxWriteBatchBlocks = REPORT_SIGNAL_STORE_MAX_BLOCKS;

    // Indexed tracks sharing a marker merge into their buffered quarters
    // first. Only after every merge succeeds may the builder write them.
    enum class BlockUpdate : uint8_t { MergeAndWrite, MergeOnly, WriteMerged };

    ReportSignalStoreService() = default;
    ~ReportSignalStoreService();

    ReportSignalStoreService(const ReportSignalStoreService &) = delete;
    ReportSignalStoreService &operator=(
        const ReportSignalStoreService &) = delete;

    void begin(StorageReadPort &read_port,
               StorageRangeWritePort &range_write_port,
               StorageAtomicWritePort &write_port);
    void begin(StorageAtomicWritePort &write_port);
    bool poll();
    OperationTicket storage_wait() const;
    void cancel();
    void reset();

    // End a complete build, not the per-track reset between block batches.
    void release_write_handles();

    // Blocks are shared through storage completion, including cancellation.
    // Direct EDF blocks include their one-second envelopes and sample map.
    // The caller must not modify them while this operation is active.
    // Track contains the accumulated bitmap, including this slot.
    // An existing block checks the replayed EDF map or merges missing cells
    // from disk for other tracks. !existing_file truncates stale bytes
    // left by an abandoned attempt at the same path.
    // Only v2 files need their headers finalized on the last block.
    // For a verified append, changed_samples bounds the new sample times.
    // An empty interval skips plot and sample map I/O.
    // A null pointer requests the ordinary full-block write.
    OperationAdmission start_block(
        const ReportSignalStoreTrack &track,
        size_t slot,
        std::shared_ptr<LargeByteBuffer> block,
        BlockUpdate update,
        bool existing_file,
        uint32_t operation_generation,
        StorageAtomicWriteLane lane,
        bool finalize_header = true,
        ReportTrackPublication *publication = nullptr,
        const NightCatalogTimeRange *changed_samples = nullptr);

    // Each batch writes the stored levels for this track. EDF detail
    // starts at one second and other tracks start with RAW.
    // Blocks must be new, present, and contiguous; existing blocks use
    // start_block() so their read/merge path stays single-block.
    OperationAdmission start_blocks(
        const ReportSignalStoreTrack &track,
        size_t first_slot,
        const std::shared_ptr<LargeByteBuffer> *blocks,
        size_t block_count,
        bool existing_file,
        uint32_t operation_generation,
        StorageAtomicWriteLane lane,
        bool finalize_header = true,
        ReportTrackPublication *publication = nullptr);

    // Closes signal files first; metadata is published only after success.
    // Protect every 25 Hz track on generation replacement, plus signals
    // with partial coverage. Append only checks changed presence pages.
    OperationAdmission start(
        std::shared_ptr<ReportSignalStoreBundle> bundle,
        uint32_t operation_generation,
        StorageAtomicWriteLane lane,
        const ReportSignalStoreMetadata &previous = {},
        uint32_t protected_signals = 0);

    // Replace only accepted metadata. Signal files and checkpoints stay intact.
    OperationAdmission start_metadata(
        ReportSignalStoreMetadata metadata,
        uint32_t operation_generation,
        StorageAtomicWriteLane lane);

    const ReportSignalStoreStatus &status() const { return status_; }
    bool committing_metadata() const { return phase_ == Phase::WaitMetadata; }
    ReportSignalStoreMetadata take_published_metadata();

private:
    enum class Phase : uint8_t {
        Idle,
        SubmitRead,
        WaitRead,
        MergeRead,
        EncodePresence,
        SubmitPresence,
        WaitPresence,
        EncodeHeader,
        SubmitHeader,
        WaitHeader,
        EncodeBlock,
        SubmitBlock,
        WaitBlock,
        SubmitFinish,
        WaitFinish,
        SelectPreservedBlock,
        SubmitPreservedRead,
        WaitPreservedRead,
        ComparePreservedSamples,
        SubmitCheckpoint,
        WaitCheckpoint,
        SubmitHistogram,
        WaitHistogram,
        SubmitSessionStatistics,
        WaitSessionStatistics,
        SubmitMetadata,
        WaitMetadata,
        Ready,
        Failed,
        Cancelled,
    };

    // Block persistence
    bool submit_read();
    bool finish_read();
    bool merge_read();
    void prepare_planes();
    bool encode_presence();
    bool stage_presence(std::shared_ptr<const LargeByteBuffer> bits);
    bool encode_current();
    bool submit_range();
    bool finish_range();
    bool finish_writes();
    void advance_level();
    void finish_blocks();

    // Checkpoint and metadata publication
    StorageWritePayload current_payload() const;
    bool current_path(char *path, size_t path_size) const;
    bool submit_current();
    bool finish_current();

    // Partial rebuild publication guard
    struct Preservation;
    bool select_preserved_block();
    bool submit_preserved_read();
    bool finish_preserved_read();
    bool compare_preserved_samples();
    void next_preserved_side();

    // Operation lifetime
    void fail(const char *error);
    void release_io();
    void clear_operation();

    StorageReadPort *read_port_ = nullptr;
    StorageRangeWritePort *range_write_port_ = nullptr;
    StorageAtomicWritePort *write_port_ = nullptr;

    // Block persistence
    ReportSignalStoreTrack track_;
    ReportTrackPublication *publication_ = nullptr;
    size_t presence_block_ = 0;
    size_t presence_cell_ = 0;
    std::shared_ptr<LargeByteBuffer> presence_bytes_;
    ReportSignalStoreLevel level_ = ReportSignalStoreLevel::Raw;
    ReportSignalStorePlaneRange range_;
    NightCatalogTimeRange write_window_{0, REPORT_SIGNAL_STORE_BLOCK_MS};
    size_t slot_ = 0;
    int16_t *raw_ = nullptr;
    const int16_t *raw_blocks_[MaxWriteBatchBlocks] = {};
    std::shared_ptr<LargeByteBuffer> blocks_[MaxWriteBatchBlocks];
    size_t block_count_ = 0;
    bool merge_only_ = false;
    bool existing_file_ = false;
    bool write_header_ = true;
    std::shared_ptr<const LargeByteBuffer> block_bytes_;
    std::shared_ptr<const StorageWriteBuffers> block_buffers_;
    size_t write_size_ = 0;
    std::shared_ptr<const LargeByteBuffer> encoded_lod_;
    std::shared_ptr<const LargeByteBuffer> one_second_lod_;
    OperationTicket read_ticket_;
    StoragePreparedRead prepared_;
    size_t read_offset_ = 0;
    uint8_t read_low_byte_ = 0;
    OperationTicket range_ticket_;

    // Checkpoint and metadata publication
    std::shared_ptr<ReportSignalStoreBundle> bundle_;
    ReportSignalStoreMetadata published_metadata_;
    OperationTicket write_ticket_;

    // Allocated in PSRAM only while checking a partial rebuild.
    Preservation *preservation_ = nullptr;

    // Operation lifetime
    uint32_t operation_generation_ = 0;
    StorageAtomicWriteLane lane_ = StorageAtomicWriteLane::Maintenance;
    Phase phase_ = Phase::Idle;
    ReportSignalStoreStatus status_;
};

}  // namespace aircannect
