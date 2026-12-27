#include "report_signal_store_service.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "little_endian.h"
#include "large_object.h"
#include "report_build_checkpoint.h"
#include "report_night_histogram.h"
#include "report_session_statistics.h"
#include "string_util.h"

#ifdef ARDUINO
#include "debug_log.h"
#endif

namespace aircannect {
namespace {

bool publishing_state(ReportSignalStoreState state) {
    return state == ReportSignalStoreState::WritingBlock ||
           state == ReportSignalStoreState::PublishingEvents ||
           state == ReportSignalStoreState::PublishingMetadata;
}

// Partial pages contain at least one sample and at least one gap.
// Full quarters use page zero and never reach this reader.
size_t partial_page_samples(const uint8_t *page) {
    if (page[ReportSamplePresence::PageBytes - 1] & ~ReportSamplePresence::LastMask) return 0;

    size_t count = 0;
    for (size_t i = 0; i < ReportSamplePresence::PageBytes; ++i) {
        count += __builtin_popcount(page[i]);
    }

    return count < ReportSamplePresence::Cells ? count : 0;
}

bool preserves_page(const uint8_t *previous, const uint8_t *next) {
    for (size_t i = 0; i < ReportSamplePresence::PageBytes; ++i) {
        if (previous[i] & ~next[i]) return false;
    }
    return true;
}

}  // namespace

struct ReportSignalStoreService::Preservation {
    static constexpr size_t ReadBytes = 4096;
    ReportSignalStoreMetadata previous;
    uint32_t signals = 0;
    size_t track_index = 0;
    size_t slot = 0;
    size_t offset = 0;
    size_t length = 0;
    size_t side = 0;
    ReportSignalStoreTrack tracks[2];
    ReportSignalStorePlaneRange ranges[2];
    bool append = false;
    bool lost_sample = false;
    size_t saved_cells = 0;
    uint8_t present[ReportSamplePresence::PageBytes] = {};
};

bool ReportSignalStoreStatus::active() const {
    return publishing_state(state);
}

bool ReportSignalStoreStatus::terminal() const {
    return state == ReportSignalStoreState::Ready ||
           state == ReportSignalStoreState::Failed ||
           state == ReportSignalStoreState::Cancelled;
}

ReportSignalStoreService::~ReportSignalStoreService() {
    cancel();
    release_write_handles();
}

void ReportSignalStoreService::release_write_handles() {
    if (range_write_port_) range_write_port_->release_handles();
}

void ReportSignalStoreService::begin(
    StorageReadPort &read_port,
    StorageRangeWritePort &range_write_port,
    StorageAtomicWritePort &write_port) {
    reset();
    read_port_ = &read_port;
    range_write_port_ = &range_write_port;
    write_port_ = &write_port;
}

void ReportSignalStoreService::begin(StorageAtomicWritePort &write_port) {
    reset();
    read_port_ = nullptr;
    range_write_port_ = nullptr;
    write_port_ = &write_port;
}

OperationAdmission ReportSignalStoreService::start_block(
    const ReportSignalStoreTrack &track,
    size_t slot,
    std::shared_ptr<LargeByteBuffer> block,
    bool existing_block,
    bool existing_file,
    uint32_t operation_generation,
    StorageAtomicWriteLane lane,
    bool finalize_header,
    ReportTrackPublication *publication,
    const NightCatalogTimeRange *changed_samples) {
    if (phase_ != Phase::Idle) return OperationAdmission::Busy;

    if (existing_block && (!read_port_ || !existing_file)) {
        copy_cstr(status_.error, sizeof(status_.error),
                  "report_signal_store_block_invalid");
        return OperationAdmission::Rejected;
    }

    const std::shared_ptr<LargeByteBuffer> blocks[] = {block};
    const OperationAdmission admission = start_blocks(
        track, slot, blocks, 1, existing_file, operation_generation,
        lane, finalize_header, publication);
    if (admission != OperationAdmission::Accepted) return admission;

    if (track.has_level(ReportSignalStoreLevel::Raw)) {
        raw_ = reinterpret_cast<int16_t *>(block->data());
    }
    if (existing_block) {
        if (changed_samples && track.fixed_header) {
            const int64_t start = track.first_block_start_ms +
                static_cast<int64_t>(slot) * REPORT_SIGNAL_STORE_BLOCK_MS;
            write_window_ = night_catalog_intersection(
                {0, REPORT_SIGNAL_STORE_BLOCK_MS},
                {changed_samples->start_ms - start, changed_samples->end_ms - start});
        }
        phase_ = Phase::SubmitRead;
    }
    return OperationAdmission::Accepted;
}

OperationAdmission ReportSignalStoreService::start_blocks(
    const ReportSignalStoreTrack &track,
    size_t first_slot,
    const std::shared_ptr<LargeByteBuffer> *blocks,
    size_t block_count,
    bool existing_file,
    uint32_t operation_generation,
    StorageAtomicWriteLane lane,
    bool finalize_header,
    ReportTrackPublication *publication) {
    if (phase_ != Phase::Idle) return OperationAdmission::Busy;

    if (!range_write_port_ || !blocks || block_count == 0 ||
        (track.storage != ReportSampleStorage::Raw) != (publication != nullptr) ||
        (track.storage == ReportSampleStorage::Edf && (!publication || !publication->direct_edf)) ||
        block_count > MaxWriteBatchBlocks ||
        (lane != StorageAtomicWriteLane::Foreground &&
         lane != StorageAtomicWriteLane::Maintenance) ||
        operation_generation == 0 ||
        first_slot >= track.block_slot_count ||
        block_count > track.block_slot_count - first_slot) {
        copy_cstr(status_.error, sizeof(status_.error),
                  "report_signal_store_blocks_invalid");
        return OperationAdmission::Rejected;
    }

    const size_t block_bytes = publication && publication->direct_edf
        ? ReportEdfQuarter::working_bytes(track.storage)
        : (REPORT_SIGNAL_STORE_BLOCK_MS / track.sample_interval_ms) * 2;
    for (size_t i = 0; i < block_count; ++i) {
        if (!blocks[i] || blocks[i]->size() != block_bytes ||
            !(track.present_blocks[(first_slot + i) / 8] &
              (1u << ((first_slot + i) % 8)))) {
            copy_cstr(status_.error, sizeof(status_.error),
                      "report_signal_store_blocks_invalid");
            return OperationAdmission::Rejected;
        }
    }

    const int64_t block_start = track.first_block_start_ms +
        static_cast<int64_t>(first_slot) * REPORT_SIGNAL_STORE_BLOCK_MS;
    const auto first_level = track.has_level(ReportSignalStoreLevel::Raw)
        ? ReportSignalStoreLevel::Raw : ReportSignalStoreLevel::OneSecond;
    ReportSignalStorePlaneRange range;
    if (!ReportSignalStoreFileCodec::plane_range(
            track, block_start, block_count, first_level, range) ||
        range.length == 0 || range.length > AC_STORAGE_RANGE_WRITE_MAX_BYTES ||
        range.length % sizeof(int16_t) != 0) {
        copy_cstr(status_.error, sizeof(status_.error),
                  "report_signal_store_blocks_range_invalid");
        return OperationAdmission::Rejected;
    }

    track_ = track;
    slot_ = first_slot;
    raw_ = nullptr;
    for (size_t i = 0; i < MaxWriteBatchBlocks; ++i) {
        blocks_[i] = i < block_count ? blocks[i] : nullptr;
        raw_blocks_[i] = blocks_[i] && first_level == ReportSignalStoreLevel::Raw
            ? reinterpret_cast<const int16_t *>(blocks_[i]->data()) : nullptr;
    }
    block_count_ = block_count;
    existing_file_ = existing_file;

    // In v3 only night.meta changes as quarters are added.
    const bool replay_first = publication && publication->direct_edf &&
        range.offset == ReportSignalStoreFileCodec::HeaderBytes;
    write_header_ = !existing_file || (!track.fixed_header && (finalize_header || replay_first));

    range_ = range;
    level_ = first_level;
    operation_generation_ = operation_generation;
    lane_ = lane;
    status_ = {};
    status_.state = ReportSignalStoreState::WritingBlock;
    status_.sleep_day = track.sleep_day;
    status_.signal_count = 1;
    publication_ = publication;
    prepare_planes();
    return OperationAdmission::Accepted;
}

OperationAdmission ReportSignalStoreService::start(
    std::shared_ptr<ReportSignalStoreBundle> bundle,
    uint32_t operation_generation,
    StorageAtomicWriteLane lane,
    const ReportSignalStoreMetadata &previous,
    uint32_t protected_signals) {
    if (phase_ != Phase::Idle) return OperationAdmission::Busy;
    if (!write_port_ || !bundle ||
        operation_generation == 0) {
        copy_cstr(status_.error, sizeof(status_.error),
                  "report_signal_store_publish_invalid");
        return OperationAdmission::Rejected;
    }

    const bool append = previous.view.night.generation == bundle->generation;
    bool protect = protected_signals != 0;
    for (size_t i = 0; !protect && i < previous.view.night.track_count; ++i) {
        ReportSignalStoreTrack old;
        previous.view.track(i, old);
        protect = append ? old.presence != nullptr : old.sample_interval_ms == 40;
    }
    if (previous.metadata && protect) {
        if (!read_port_ || (append && protected_signals)) {
            copy_cstr(status_.error, sizeof(status_.error),
                      "report_preservation_generation_invalid");
            return OperationAdmission::Rejected;
        }

        preservation_ = LargeObject::create<Preservation>();
        if (!preservation_) {
            copy_cstr(status_.error, sizeof(status_.error),
                      "report_preservation_allocation_failed");
            return OperationAdmission::Rejected;
        }
        preservation_->previous = previous;
        preservation_->append = append;
        preservation_->signals = protected_signals;
    }

    bundle_ = std::move(bundle);
    published_metadata_ = {};
    operation_generation_ = operation_generation;
    lane_ = lane;
    status_ = {};
    status_.sleep_day = bundle_->sleep_day;
    status_.signal_count = bundle_->signal_count();
    status_.signal_index = status_.signal_count;
    phase_ = range_write_port_ ? Phase::SubmitFinish :
        preservation_ ? Phase::SelectPreservedBlock : Phase::SubmitEvents;
    status_.state = ReportSignalStoreState::PublishingEvents;
    return OperationAdmission::Accepted;
}

OperationAdmission ReportSignalStoreService::start_metadata(
    ReportSignalStoreMetadata metadata,
    uint32_t operation_generation,
    StorageAtomicWriteLane lane) {
    if (phase_ != Phase::Idle) return OperationAdmission::Busy;

    std::shared_ptr<ReportSignalStoreBundle> bundle(
        LargeObject::create<ReportSignalStoreBundle>(),
        LargeObject::destroy<ReportSignalStoreBundle>);
    if (!bundle) {
        fail("report_signal_store_allocation_failed");
        return OperationAdmission::Rejected;
    }
    bundle->sleep_day = metadata.view.night.sleep_day;
    bundle->generation = metadata.view.night.generation;
    bundle->source_revision = metadata.view.night.source_revision;
    bundle->metadata = std::move(metadata.metadata);
    bundle->metadata_view = metadata.view;

    const auto admitted = start(std::move(bundle), operation_generation, lane);
    if (admitted == OperationAdmission::Accepted) {
        phase_ = Phase::SubmitMetadata;
        status_.state = ReportSignalStoreState::PublishingMetadata;
    }
    return admitted;
}

bool ReportSignalStoreService::submit_read() {
    char path[AC_STORAGE_PATH_MAX] = {};
    const uint16_t page = presence_bytes_ ? 0 : track_.presence_page(slot_);
    if (publication_ && publication_->direct_edf && !page) {
        // A full quarter has no page. Its replacement must be full too.
        if (!ReportEdfQuarter::full(*blocks_[0])) fail("report_source_changed_incomplete");
        else prepare_planes();
        return true;
    }

    const bool have_path = page
        ? report_signal_store_presence_path(track_, path, sizeof(path))
        : report_signal_store_signal_path(track_, ReportSignalStoreLevel::Raw, path, sizeof(path));

    if (!have_path) {
        fail("report_signal_store_block_path_invalid");
        return true;
    }

    StorageReadCommand command;
    command.path = path;
    command.offset = page ? (page - 1) * ReportSamplePresence::PageBytes : range_.offset;
    command.length = page ? ReportSamplePresence::PageBytes : range_.length;
    command.generation = operation_generation_;
    command.lane = lane_ == StorageAtomicWriteLane::Foreground
        ? StorageReadLane::Foreground : StorageReadLane::Maintenance;

    const OperationSubmission submission = read_port_->request_read(command);
    if (submission.admission == OperationAdmission::Busy) return false;
    if (!submission.accepted()) {
        fail("report_signal_store_read_rejected");
        return true;
    }

    read_ticket_ = submission.ticket;
    phase_ = Phase::WaitRead;
    return true;
}

bool ReportSignalStoreService::finish_read() {
    StorageReadCompletion completion;
    if (!read_port_->take_completion(read_ticket_, completion)) return false;

    read_ticket_ = {};
    prepared_ = completion.prepared;
    const size_t expected = !presence_bytes_ && track_.presence_page(slot_)
        ? ReportSamplePresence::PageBytes : range_.length;

    if (completion.outcome.disposition != OperationDisposition::Succeeded ||
        !prepared_.valid() || prepared_.length != expected) {
        fail(completion.error[0] ? completion.error
                                 : "report_signal_store_read_failed");
        return true;
    }

    phase_ = Phase::MergeRead;
    return true;
}

bool ReportSignalStoreService::merge_read() {
    // The committed page identifies the cells to preserve across an
    // append. Unpublished words from an interrupted RAW write do not.
    if (!presence_bytes_ && track_.presence_page(slot_)) {
        const auto page = read_port_->view_prepared(prepared_);
        if (page.state == PreparedByteReadState::Retry) return false;
        if (!page.valid() || page.length != ReportSamplePresence::PageBytes) {
            fail("report_presence_read_incomplete");
            return true;
        }

        if (!partial_page_samples(page.data)) {
            fail("report_presence_invalid");
            return true;
        }

        if (publication_->direct_edf) {
            const auto &block = *blocks_[0];
            const auto *bits = block.data() + ReportEdfQuarter::presence_offset(block);
            if (!preserves_page(page.data, bits)) {
                fail("report_source_changed_incomplete");
                return true;
            }

            read_port_->release_prepared(prepared_);
            prepared_ = {};
            prepare_planes();
            return true;
        }

        presence_bytes_ = LargeByteBuffer::allocate_shared(page.length);
        if (!presence_bytes_) {
            fail("report_presence_allocation_failed");
            return true;
        }
        memcpy(presence_bytes_->data(), page.data, page.length);
        read_port_->release_prepared(prepared_);
        prepared_ = {};
        phase_ = Phase::SubmitRead;
        return true;
    }

    uint8_t bytes[512];
    const size_t wanted = std::min(sizeof(bytes), range_.length - read_offset_);
    const PreparedByteRead read = read_port_->read_prepared(
        prepared_, read_offset_, bytes, wanted);

    if (read.state == PreparedByteReadState::Retry) return false;
    if (read.state != PreparedByteReadState::Data ||
        read.bytes == 0 || read.bytes > wanted) {
        fail("report_signal_store_read_incomplete");
        return true;
    }

    // Prepared reads can split a cell between polls. Preserve supplied samples.
    for (size_t i = 0; i < read.bytes; ++i) {
        const size_t position = read_offset_ + i;
        if (position % sizeof(int16_t) == 0) {
            read_low_byte_ = bytes[i];
        } else {
            const size_t index = position / sizeof(int16_t);
            if (raw_[index] != track_.missing_value) continue;
            if (presence_bytes_ && !(presence_bytes_->data()[index / 8] & (1u << (index % 8)))) {
                continue;
            }
            const uint8_t cell[] = {read_low_byte_, bytes[i]};
            raw_[index] = static_cast<int16_t>(LittleEndian::get_le16(cell));
        }
    }

    read_offset_ += read.bytes;
    if (read_offset_ == range_.length) {
        read_port_->release_prepared(prepared_);
        prepared_ = {};
        presence_bytes_.reset();
        prepare_planes();
    }
    return true;
}

uint16_t ReportTrackPublication::allocate_page(size_t slot) const {
    // Reserve both the published pages and this build's staged pages.
    // Reuse a dirty page on the next flush, even under a small RAM budget.
    uint8_t used[ReportSamplePresence::MaxPages / 8] = {};
    for (size_t i = 0; i < REPORT_SIGNAL_STORE_MAX_BLOCKS; ++i) {
        const auto old = published.presence_page(i);
        const auto next = LittleEndian::get_le16(index.bytes + 2 * i);
        if (i == slot && next && next != old) return next;

        for (auto page : {old, next}) {
            if (page) used[(page - 1) / 8] |= 1u << ((page - 1) % 8);
        }
    }

    // Always use the first hole. The storage port cannot write past EOF.
    for (size_t i = 0; i < ReportSamplePresence::MaxPages; ++i) {
        if (!(used[i / 8] & (1u << (i % 8)))) return i + 1;
    }
    return 0;
}

void ReportSignalStoreService::prepare_planes() {
    if (!write_window_.valid()) {
        finish_blocks();
        return;
    }

    if (publication_ && presence_block_ < block_count_) {
        phase_ = Phase::EncodePresence;
        return;
    }

    // Existing slots are written individually. The old coverage is checked
    // and new presence pages staged before any published plane is touched.
    if (publication_ && publication_->published.block_present(slot_)) {
        const auto &saved = *publication_->recovery;
        auto marked = ReportSignalStoreNightCodec::mark_rewrite(
            saved, publication_->metadata_index, slot_);

        if (!marked.metadata) {
            fail("report_plot_marker_allocation_failed");
            return;
        }
        if (marked.metadata != saved.metadata) {
            published_metadata_ = std::move(marked);
            phase_ = Phase::SubmitMetadata;
            return;
        }
    }

    phase_ = write_header_ ? Phase::EncodeHeader : Phase::EncodeBlock;
}

bool ReportSignalStoreService::encode_presence() {
    if (publication_->direct_edf) {
        const auto &block = blocks_[presence_block_];
        if (ReportEdfQuarter::full(*block)) return stage_presence({});

        auto bits = LargeByteBuffer::slice(
            block, ReportEdfQuarter::presence_offset(*block), ReportSamplePresence::PageBytes);
        if (!bits) {
            fail("report_presence_allocation_failed");
            return true;
        }
        return stage_presence(std::move(bits));
    }

    // An uninterrupted quarter needs only the zero entry in night.meta.
    // Allocate one page at the first missing word, after merging any old RAW.
    constexpr size_t cells = ReportSamplePresence::Cells;
    const auto *raw = raw_blocks_[presence_block_];
    const size_t end = std::min(cells, presence_cell_ + 2048);
    for (; presence_cell_ < end; ++presence_cell_) {
        if (raw[presence_cell_] != track_.missing_value) continue;
        if (!presence_bytes_) {
            presence_bytes_ = LargeByteBuffer::allocate_shared(ReportSamplePresence::PageBytes);
            if (!presence_bytes_) {
                fail("report_presence_allocation_failed");
                return true;
            }

            memset(presence_bytes_->data(), 0xff, presence_bytes_->size());
            presence_bytes_->data()[ReportSamplePresence::PageBytes - 1] = ReportSamplePresence::LastMask;
        }
        presence_bytes_->data()[presence_cell_ / 8] &= ~(1u << (presence_cell_ % 8));
    }
    if (presence_cell_ != cells) return true;

    presence_cell_ = 0;
    return stage_presence(std::move(presence_bytes_));
}

bool ReportSignalStoreService::stage_presence(std::shared_ptr<const LargeByteBuffer> bits) {
    const size_t slot = slot_ + presence_block_++;
    auto *entry = publication_->index.bytes + slot * 2;
    if (!bits) {
        LittleEndian::put_le16(entry, 0);
        prepare_planes();
        return true;
    }

    const uint16_t page = publication_->allocate_page(slot);
    if (!page) {
        fail("report_presence_index_full");
        return true;
    }

    LittleEndian::put_le16(entry, page);
    block_bytes_ = std::move(bits);
    write_size_ = block_bytes_->size();
    phase_ = Phase::SubmitPresence;
    return true;
}

bool ReportSignalStoreService::encode_current() {
    const int64_t block_start = track_.first_block_start_ms +
        static_cast<int64_t>(slot_) * REPORT_SIGNAL_STORE_BLOCK_MS;

    if (!ReportSignalStoreFileCodec::plane_range(
            track_, block_start, block_count_, level_, range_)) {
        fail("report_signal_store_block_range_invalid");
        return true;
    }

    const bool direct = publication_ && publication_->direct_edf;
    if (!encoded_lod_ && level_ != ReportSignalStoreLevel::Raw) {
        if (direct && level_ == ReportSignalStoreLevel::OneSecond) {
            constexpr size_t bytes = ReportEdfQuarter::SecondsBytes;
            if (block_count_ == 1) {
                const auto &block = blocks_[0];
                encoded_lod_ = LargeByteBuffer::slice(
                    block, ReportEdfQuarter::seconds_offset(*block), bytes);
            } else {
                auto seconds = LargeByteBuffer::allocate(bytes * block_count_);
                if (seconds) {
                    for (size_t i = 0; i < block_count_; ++i) {
                        const auto &block = *blocks_[i];
                        memcpy(seconds->data() + i * bytes,
                               block.data() + ReportEdfQuarter::seconds_offset(block), bytes);
                    }
                    encoded_lod_ = LargeByteBuffer::freeze(std::move(seconds));
                }
            }
        } else {
            encoded_lod_ = ReportSignalStoreFileCodec::encode_blocks(
                track_, level_, slot_, raw_blocks_, block_count_, false,
                one_second_lod_.get());
        }
        if (!encoded_lod_) {
            fail("report_signal_store_lod_encode_failed");
            return true;
        }
        if (level_ == ReportSignalStoreLevel::OneSecond) {
            one_second_lod_ = encoded_lod_;
        } else {
            one_second_lod_.reset();
        }
    }

    const bool include_header = phase_ == Phase::EncodeHeader &&
        range_.offset == ReportSignalStoreFileCodec::HeaderBytes;
    const bool separate_header = phase_ == Phase::EncodeHeader && !include_header;
    block_buffers_.reset();
    if (separate_header) {
        block_bytes_ = ReportSignalStoreFileCodec::encode_header(track_, level_);
    } else {
        bool share_bytes = static_cast<bool>(encoded_lod_);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        share_bytes = true;
#endif
        if (write_window_.start_ms || write_window_.end_ms < REPORT_SIGNAL_STORE_BLOCK_MS) {
            // These are actual sample times on the track grid. Keep the
            // complete one-second plane for computing ten-second envelopes.
            const size_t first = write_window_.start_ms / range_.interval_ms;
            const size_t last = (write_window_.end_ms - 1) / range_.interval_ms;
            const size_t cell_bytes = range_.envelope ? 4 : 2;
            const size_t skip = first * cell_bytes;
            range_.offset += skip;
            range_.length = (last - first + 1) * cell_bytes;

            auto plane = encoded_lod_;
            if (!plane) {
                plane = share_bytes ? blocks_[0] : ReportSignalStoreFileCodec::encode_block(
                    track_, level_, slot_, raw_blocks_[0]);
            }
            block_bytes_ = LargeByteBuffer::slice(plane, skip, range_.length);
        } else if (share_bytes) {
            block_bytes_ = include_header
                ? ReportSignalStoreFileCodec::encode_header(track_, level_)
                : nullptr;

            auto buffers = std::shared_ptr<StorageWriteBuffers>(
                LargeObject::create<StorageWriteBuffers>(),
                LargeObject::destroy<StorageWriteBuffers>);
            const size_t parts = encoded_lod_ ? 1 : block_count_;
            const bool allocated_parts = buffers && buffers->allocate(parts);
            if (!allocated_parts || (include_header && !block_bytes_)) {
#ifdef ARDUINO
                const MemoryStatus memory = Memory::status();
                const char *site = !buffers ? "write_object" :
                    !allocated_parts ? "write_parts" : "write_header";
                const size_t bytes = !buffers ? sizeof(StorageWriteBuffers) :
                    !allocated_parts ? parts * sizeof(std::shared_ptr<const LargeByteBuffer>) :
                    ReportSignalStoreFileCodec::HeaderBytes;
                Log::logf(CAT_REPORT, LOG_WARN,
                          "alloc site=%s bytes=%u parts=%u free=%u largest=%u heap=%u\n",
                          site, static_cast<unsigned>(bytes),
                          static_cast<unsigned>(parts),
                          static_cast<unsigned>(memory.psram_free),
                          static_cast<unsigned>(memory.psram_max_alloc),
                          static_cast<unsigned>(memory.heap_free));
#endif
                fail("report_signal_store_block_allocation_failed");
                return true;
            }
            for (size_t i = 0; i < parts; ++i) {
                auto part = encoded_lod_ ? encoded_lod_ : blocks_[i];
                if (direct && !encoded_lod_) {
                    part = LargeByteBuffer::slice(part, 0, ReportEdfQuarter::RawBytes);
                    if (!part) {
                        fail("report_signal_store_block_allocation_failed");
                        return true;
                    }
                }
                *buffers->append() = std::move(part);
            }
            block_buffers_ = std::move(buffers);
        } else {
            block_bytes_ = ReportSignalStoreFileCodec::encode_blocks(
                track_, level_, slot_, raw_blocks_, block_count_, include_header);
        }
        if (include_header) {
            range_.offset = 0;
            range_.length += ReportSignalStoreFileCodec::HeaderBytes;
        }
    }

    const size_t expected = separate_header
        ? ReportSignalStoreFileCodec::HeaderBytes : range_.length;

    StorageRangeWriteCommand payload;
    payload.bytes = block_bytes_;
    payload.buffers = block_buffers_;
    write_size_ = payload.size();
    if (write_size_ != expected ||
        expected == 0 || expected > AC_STORAGE_RANGE_WRITE_MAX_BYTES) {
        fail("report_signal_store_block_encode_failed");
        return true;
    }

    phase_ = separate_header
        ? Phase::SubmitHeader : Phase::SubmitBlock;
    return true;
}

bool ReportSignalStoreService::submit_range() {
    char path[AC_STORAGE_PATH_MAX] = {};

    const bool presence = phase_ == Phase::SubmitPresence;
    const bool have_path = presence
        ? report_signal_store_presence_path(track_, path, sizeof(path))
        : report_signal_store_signal_path(track_, level_, path, sizeof(path));

    if (!have_path) {
        fail("report_signal_store_block_path_invalid");
        return true;
    }

    const bool header = phase_ == Phase::SubmitHeader;
    StorageRangeWriteCommand command;
    command.path = path;
    command.bytes = block_bytes_;
    command.buffers = block_buffers_;
    if (presence) {
        const auto page = track_.presence_page(slot_ + presence_block_ - 1);
        command.offset = (page - 1) * ReportSamplePresence::PageBytes;
    } else {
        command.offset = header ? 0 : range_.offset;
        command.truncate = command.offset == 0 && !existing_file_;
    }
    command.retain_handle = true;
    command.generation = operation_generation_;
    command.lane = lane_;

    const OperationSubmission submission =
        range_write_port_->request_write(command);

    if (submission.admission == OperationAdmission::Busy) return false;
    if (!submission.accepted()) {
        fail("report_signal_store_range_write_rejected");
        return true;
    }

    range_ticket_ = submission.ticket;
    phase_ = presence ? Phase::WaitPresence :
        header ? Phase::WaitHeader : Phase::WaitBlock;
    return true;
}

bool ReportSignalStoreService::finish_range() {
    StorageRangeWriteCompletion completion;
    if (!range_write_port_->take_completion(range_ticket_, completion)) {
        return false;
    }

    range_ticket_ = {};

    if (completion.outcome.disposition != OperationDisposition::Succeeded ||
        completion.bytes_written != write_size_) {
        fail(completion.error[0] ? completion.error
                                 : "report_signal_store_range_write_failed");
        return true;
    }

    status_.bytes_written += completion.bytes_written;
    if (phase_ == Phase::WaitPresence) {
        prepare_planes();
    } else if (phase_ == Phase::WaitHeader) {
        phase_ = Phase::EncodeBlock;
    } else {
        advance_level();
    }
    block_bytes_.reset();
    block_buffers_.reset();
    return true;
}

bool ReportSignalStoreService::finish_writes() {
    if (phase_ == Phase::SubmitFinish) {
        StorageRangeWriteCommand command;
        command.finish = true;
        command.generation = operation_generation_;
        command.lane = lane_;
        const auto submission = range_write_port_->request_write(command);
        if (submission.admission == OperationAdmission::Busy) return false;
        if (!submission.accepted()) {
            fail("report_signal_store_finish_rejected");
            return true;
        }
        range_ticket_ = submission.ticket;
        phase_ = Phase::WaitFinish;
        return true;
    }

    StorageRangeWriteCompletion completion;
    if (!range_write_port_->take_completion(range_ticket_, completion)) return false;
    range_ticket_ = {};
    if (completion.outcome.disposition != OperationDisposition::Succeeded) {
        fail(completion.error[0] ? completion.error : "report_signal_store_close_failed");
    } else {
        phase_ = preservation_ ? Phase::SelectPreservedBlock : Phase::SubmitEvents;
    }
    return true;
}

bool ReportSignalStoreService::select_preserved_block() {
    auto &check = *preservation_;
    if (check.track_index == check.previous.view.night.track_count) {
        LargeObject::destroy(preservation_);
        preservation_ = nullptr;
        phase_ = Phase::SubmitEvents;
        return true;
    }

    if (!check.tracks[0].sample_interval_ms) {
        check.previous.view.track(check.track_index, check.tracks[0]);
        const auto &old = check.tracks[0];
        const bool protect = check.append ? old.presence != nullptr :
            old.sample_interval_ms == 40 || (check.signals & report_signal_bit(old.signal));
        if (!old.valid_sample_count || !protect) {
            ++check.track_index;
            check.tracks[0] = {};
            return true;
        }

        bool matched = false;
        for (size_t i = 0; i < bundle_->metadata_view.night.track_count; ++i) {
            bundle_->metadata_view.track(i, check.tracks[1]);
            const auto &next = check.tracks[1];
            if (next.signal == old.signal &&
                (!check.append || (next.presence && next.track_index == old.track_index)) &&
                next.sample_interval_ms == old.sample_interval_ms &&
                next.grid_phase_ms == old.grid_phase_ms &&
                next.first_valid_sample_ms <= old.first_valid_sample_ms &&
                next.last_valid_sample_ms >= old.last_valid_sample_ms &&
                next.valid_sample_count >= old.valid_sample_count) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            fail("report_source_changed_incomplete");
            return true;
        }
    }

    const auto &old = check.tracks[0];
    if (check.slot == old.block_slot_count) {
        // A rebuild visits the entire old track. An inconsistent bitmap is
        // a storage error, not proof that the source revision lost samples.
        if (!check.append && old.presence && check.saved_cells != old.valid_sample_count) {
            fail("report_presence_invalid");
            return true;
        }
        if (check.lost_sample) {
            fail("report_source_changed_incomplete");
            return true;
        }

        ++check.track_index;
        check.slot = 0;
        check.saved_cells = 0;
        check.tracks[0] = {};
        return true;
    }
    if (!(old.present_blocks[check.slot / 8] & (1u << (check.slot % 8)))) {
        ++check.slot;
        return true;
    }

    const int64_t start = old.first_block_start_ms +
        static_cast<int64_t>(check.slot) * REPORT_SIGNAL_STORE_BLOCK_MS;
    for (size_t side = 0; side < 2; ++side) {
        const auto &track = check.tracks[side];
        auto &range = check.ranges[side];
        if (!track.presence) {
            if (!ReportSignalStoreFileCodec::plane_range(
                    track, start, 1, ReportSignalStoreLevel::Raw, range) || !range.length) {
                fail("report_source_changed_incomplete");
                return true;
            }
            continue;
        }

        // Slot numbers belong to a report's own time origin. Even when that
        // origin moves, compare both tracks at the same absolute quarter.
        const auto slot = (start - track.first_block_start_ms) / REPORT_SIGNAL_STORE_BLOCK_MS;
        if (slot < 0 || slot >= track.block_slot_count ||
            !(track.present_blocks[slot / 8] & (1u << (slot % 8)))) {
            fail("report_source_changed_incomplete");
            return true;
        }

        const auto page = track.presence_page(slot);
        range.length = page ? ReportSamplePresence::PageBytes : 0;
        range.offset = page ? (page - 1) * ReportSamplePresence::PageBytes : 0;
    }

    // Within a generation identical page references are immutable. Never
    // skip the comparison on the basis of equal offsets across generations.
    if (check.append && check.ranges[0].length == check.ranges[1].length &&
        check.ranges[0].offset == check.ranges[1].offset) {
        ++check.slot;
        return true;
    }

    check.offset = 0;
    check.side = 0;
    phase_ = Phase::SubmitPreservedRead;
    return true;
}

bool ReportSignalStoreService::submit_preserved_read() {
    auto &check = *preservation_;
    const auto &track = check.tracks[check.side];
    const auto &range = check.ranges[check.side];
    if (!range.length) {
        // Full block. The unused high bits of the final byte stay clear.
        if (!check.side) {
            memset(check.present, 0xff, sizeof(check.present));
            check.present[sizeof(check.present) - 1] = ReportSamplePresence::LastMask;
            check.saved_cells += ReportSamplePresence::Cells;
        }
        next_preserved_side();
        return true;
    }

    char path[AC_STORAGE_PATH_MAX] = {};
    const bool have_path = track.presence
        ? report_signal_store_presence_path(track, path, sizeof(path))
        : report_signal_store_signal_path(track, ReportSignalStoreLevel::Raw, path, sizeof(path));

    if (!have_path) {
        fail("report_preservation_path_invalid");
        return true;
    }

    check.length = std::min(Preservation::ReadBytes, range.length - check.offset);
    StorageReadCommand command;
    command.path = path;
    command.offset = range.offset + check.offset;
    command.length = check.length;
    command.generation = operation_generation_;
    command.lane = lane_ == StorageAtomicWriteLane::Foreground
        ? StorageReadLane::Foreground : StorageReadLane::Maintenance;

    const auto submission = read_port_->request_read(command);
    if (submission.admission == OperationAdmission::Busy) return false;
    if (!submission.accepted()) {
        fail("report_preservation_read_rejected");
        return true;
    }
    read_ticket_ = submission.ticket;
    phase_ = Phase::WaitPreservedRead;
    return true;
}

bool ReportSignalStoreService::finish_preserved_read() {
    StorageReadCompletion completion;
    if (!read_port_->take_completion(read_ticket_, completion)) return false;
    read_ticket_ = {};

    auto &check = *preservation_;
    prepared_ = completion.prepared;
    if (completion.outcome.disposition != OperationDisposition::Succeeded ||
        !completion.prepared.valid() || completion.prepared.length != check.length) {
        fail(completion.error[0] ? completion.error : "report_preservation_read_failed");
        return true;
    }

    phase_ = Phase::ComparePreservedSamples;
    return true;
}

bool ReportSignalStoreService::compare_preserved_samples() {
    auto &check = *preservation_;
    const auto bytes = read_port_->view_prepared(prepared_);
    if (bytes.state == PreparedByteReadState::Retry) return false;

    if (!bytes.valid() || bytes.length != check.length) {
        fail("report_preservation_read_incomplete");
        return true;
    }

    const auto &track = check.tracks[check.side];
    if (track.presence) {
        const auto count = partial_page_samples(bytes.data);
        if (!count) {
            fail("report_presence_invalid");
            return true;
        }

        if (!check.side) {
            memcpy(check.present, bytes.data, bytes.length);
            check.saved_cells += count;
        } else if (!preserves_page(check.present, bytes.data)) {
            check.lost_sample = true;
        }
    } else {
        // Legacy planes use their own signed missing marker. Keep only a
        // bit per cell between the old and new reads, never a second ticket.
        for (size_t i = 0; i < check.length; i += 2) {
            const int16_t raw = static_cast<int16_t>(LittleEndian::get_le16(bytes.data + i));
            const size_t cell = (check.offset + i) / 2;
            const uint8_t bit = 1u << (cell % 8);
            if (!check.side) {
                if (raw != track.missing_value) check.present[cell / 8] |= bit;
                else check.present[cell / 8] &= ~bit;
            } else if ((check.present[cell / 8] & bit) && raw == track.missing_value) {
                fail("report_source_changed_incomplete");
                return true;
            }
        }
    }

    read_port_->release_prepared(prepared_);
    prepared_ = {};
    check.offset += check.length;
    if (check.offset == check.ranges[check.side].length) next_preserved_side();
    else phase_ = Phase::SubmitPreservedRead;
    return true;
}

void ReportSignalStoreService::next_preserved_side() {
    auto &check = *preservation_;
    check.offset = 0;
    if (!check.side) {
        check.side = 1;
        phase_ = Phase::SubmitPreservedRead;
    } else {
        ++check.slot;
        phase_ = Phase::SelectPreservedBlock;
    }
}

void ReportSignalStoreService::advance_level() {
    encoded_lod_.reset();

    if (level_ == ReportSignalStoreLevel::Raw &&
        (track_.lod_mask & REPORT_SIGNAL_STORE_LOD_1S)) {
        level_ = ReportSignalStoreLevel::OneSecond;
    } else if (level_ != ReportSignalStoreLevel::TenSeconds &&
               (track_.lod_mask & REPORT_SIGNAL_STORE_LOD_10S)) {
        level_ = ReportSignalStoreLevel::TenSeconds;
    } else {
        finish_blocks();
        return;
    }

    phase_ = write_header_ ? Phase::EncodeHeader : Phase::EncodeBlock;
}

void ReportSignalStoreService::finish_blocks() {
    one_second_lod_.reset();
    raw_ = nullptr;
    for (size_t i = 0; i < MaxWriteBatchBlocks; ++i) {
        raw_blocks_[i] = nullptr;
        blocks_[i].reset();
    }
    block_count_ = 0;
    status_.signal_index = 1;
    phase_ = Phase::Ready;
    status_.state = ReportSignalStoreState::Ready;
}

StorageWritePayload ReportSignalStoreService::current_payload() const {
    if (publication_) return {published_metadata_.metadata};
    if (!bundle_) return {};

    switch (phase_) {
        case Phase::SubmitEvents:
        case Phase::WaitEvents:
            return {bundle_->events};
        case Phase::SubmitMetadata:
        case Phase::WaitMetadata:
            return {bundle_->metadata};
        case Phase::SubmitCheckpoint:
        case Phase::WaitCheckpoint:
            return {bundle_->checkpoint};
        case Phase::SubmitHistogram:
        case Phase::WaitHistogram:
            return {bundle_->histogram};
        case Phase::SubmitSessionStatistics:
        case Phase::WaitSessionStatistics:
            return bundle_->session_statistics;
        default:
            return {};
    }
}

bool ReportSignalStoreService::current_path(
    char *path,
    size_t path_size) const {
    if (publication_) {
        return report_signal_store_night_path(track_.sleep_day, path, path_size);
    }
    if (!bundle_) return false;

    switch (phase_) {
        case Phase::SubmitEvents:
        case Phase::WaitEvents:
            return report_signal_store_events_path(
                bundle_->sleep_day,
                bundle_->generation,
                path,
                path_size);
        case Phase::SubmitMetadata:
        case Phase::WaitMetadata:
            return report_signal_store_night_path(
                bundle_->sleep_day, path, path_size);
        case Phase::SubmitCheckpoint:
        case Phase::WaitCheckpoint:
            return report_build_checkpoint_path(
                bundle_->sleep_day, bundle_->generation,
                bundle_->checkpoint_slot, path, path_size);
        case Phase::SubmitHistogram:
        case Phase::WaitHistogram:
            return ReportNightHistogramCodec::path(
                bundle_->metadata_view.night, path, path_size);
        case Phase::SubmitSessionStatistics:
        case Phase::WaitSessionStatistics:
            return ReportSessionStatistics::path(
                bundle_->metadata_view.night, path, path_size);
        default:
            return false;
    }
}

bool ReportSignalStoreService::submit_current() {
    char path[AC_STORAGE_PATH_MAX] = {};
    auto payload = current_payload();
    if (!write_port_ || !payload ||
        !current_path(path, sizeof(path))) {
        fail("report_signal_store_publish_invalid");
        return true;
    }

    StorageAtomicWriteCommand command;
    command.path = path;
    static_cast<StorageWritePayload &>(command) = std::move(payload);
    command.lane = lane_;
    command.generation = operation_generation_;
    const OperationSubmission submission = write_port_->request_write(command);
    if (submission.admission == OperationAdmission::Busy) return false;
    if (!submission.accepted()) {
        fail("report_signal_store_write_rejected");
        return true;
    }

    write_ticket_ = submission.ticket;
    switch (phase_) {
        case Phase::SubmitEvents:
            phase_ = Phase::WaitEvents;
            break;
        case Phase::SubmitMetadata:
            phase_ = Phase::WaitMetadata;
            break;
        case Phase::SubmitCheckpoint:
            phase_ = Phase::WaitCheckpoint;
            break;
        case Phase::SubmitHistogram:
            phase_ = Phase::WaitHistogram;
            break;
        case Phase::SubmitSessionStatistics:
            phase_ = Phase::WaitSessionStatistics;
            break;
        default:
            fail("report_signal_store_publish_phase_invalid");
            break;
    }
    return true;
}

bool ReportSignalStoreService::finish_current() {
    if (!write_port_ || !write_ticket_.valid()) {
        fail("report_signal_store_publish_invalid");
        return true;
    }

    StorageAtomicWriteCompletion completion;
    if (!write_port_->take_completion(write_ticket_, completion)) return false;
    write_ticket_ = {};

    const auto expected = current_payload();
    if (completion.outcome.disposition != OperationDisposition::Succeeded ||
        !expected || completion.bytes_written != expected.size()) {
        fail(completion.error[0] ? completion.error
                                 : "report_signal_store_write_failed");
        return true;
    }
    status_.bytes_written += completion.bytes_written;

    switch (phase_) {
        case Phase::WaitEvents:
            bundle_->release_events();
            phase_ = bundle_->checkpoint ? Phase::SubmitCheckpoint
                                         : Phase::SubmitMetadata;
            status_.state = ReportSignalStoreState::PublishingMetadata;
            break;
        case Phase::WaitCheckpoint:
            bundle_->checkpoint.reset();
            phase_ = bundle_->histogram ? Phase::SubmitHistogram : Phase::SubmitMetadata;
            break;
        case Phase::WaitHistogram:
            bundle_->histogram.reset();
            phase_ = bundle_->session_statistics ? Phase::SubmitSessionStatistics
                                                : Phase::SubmitMetadata;
            break;
        case Phase::WaitSessionStatistics:
            bundle_->session_statistics.reset();
            phase_ = Phase::SubmitMetadata;
            break;
        case Phase::WaitMetadata:
            if (publication_) {
                *publication_->recovery = std::move(published_metadata_);
                phase_ = write_header_ ? Phase::EncodeHeader : Phase::EncodeBlock;
                break;
            }

            published_metadata_ = {bundle_->metadata, bundle_->metadata_view};
            phase_ = Phase::Ready;
            status_.state = ReportSignalStoreState::Ready;
            bundle_.reset();
            break;
        default:
            fail("report_signal_store_publish_phase_invalid");
            break;
    }
    return true;
}

OperationTicket ReportSignalStoreService::storage_wait() const {
    if (read_ticket_.valid()) return read_ticket_;
    if (range_ticket_.valid()) return range_ticket_;
    return write_ticket_;
}

bool ReportSignalStoreService::poll() {
    switch (phase_) {
        case Phase::SubmitRead:
            return submit_read();
        case Phase::WaitRead:
            return finish_read();
        case Phase::MergeRead:
            return merge_read();
        case Phase::EncodePresence:
            return encode_presence();
        case Phase::EncodeHeader:
        case Phase::EncodeBlock:
            return encode_current();
        case Phase::SubmitPresence:
        case Phase::SubmitHeader:
        case Phase::SubmitBlock:
            return submit_range();
        case Phase::WaitPresence:
        case Phase::WaitHeader:
        case Phase::WaitBlock:
            return finish_range();
        case Phase::SubmitFinish:
        case Phase::WaitFinish:
            return finish_writes();
        case Phase::SelectPreservedBlock:
            return select_preserved_block();
        case Phase::SubmitPreservedRead:
            return submit_preserved_read();
        case Phase::WaitPreservedRead:
            return finish_preserved_read();
        case Phase::ComparePreservedSamples:
            return compare_preserved_samples();
        case Phase::SubmitEvents:
        case Phase::SubmitCheckpoint:
        case Phase::SubmitHistogram:
        case Phase::SubmitMetadata:
        case Phase::SubmitSessionStatistics:
            return submit_current();
        case Phase::WaitEvents:
        case Phase::WaitCheckpoint:
        case Phase::WaitHistogram:
        case Phase::WaitMetadata:
        case Phase::WaitSessionStatistics:
            return finish_current();
        case Phase::Idle:
        case Phase::Ready:
        case Phase::Failed:
        case Phase::Cancelled:
            return false;
    }
    return false;
}

void ReportSignalStoreService::fail(const char *error) {
    copy_cstr(status_.error, sizeof(status_.error), error);
    release_io();
    phase_ = Phase::Failed;
    status_.state = ReportSignalStoreState::Failed;
    bundle_.reset();
    published_metadata_ = {};
}

void ReportSignalStoreService::cancel() {
    if (phase_ == Phase::Idle || phase_ == Phase::Ready ||
        phase_ == Phase::Failed || phase_ == Phase::Cancelled) {
        return;
    }

    release_io();
    phase_ = Phase::Cancelled;
    status_.state = ReportSignalStoreState::Cancelled;
    bundle_.reset();
    published_metadata_ = {};
}

void ReportSignalStoreService::release_io() {
    publication_ = nullptr;
    presence_bytes_.reset();
    presence_cell_ = presence_block_ = 0;

    if (preservation_) {
        LargeObject::destroy(preservation_);
        preservation_ = nullptr;
    }

    if (read_ticket_.valid() && read_port_) {
        (void)read_port_->abandon(read_ticket_);
    }
    read_ticket_ = {};
    if (prepared_.valid() && read_port_) {
        read_port_->release_prepared(prepared_);
    }
    prepared_ = {};

    if (range_ticket_.valid() && range_write_port_) {
        (void)range_write_port_->abandon(range_ticket_);
    }
    range_ticket_ = {};
    // The storage owner retains shared bytes if cancellation is still queued.
    block_bytes_.reset();
    block_buffers_.reset();
    encoded_lod_.reset();
    one_second_lod_.reset();
    write_size_ = 0;
    raw_ = nullptr;
    for (size_t i = 0; i < MaxWriteBatchBlocks; ++i) {
        raw_blocks_[i] = nullptr;
        blocks_[i].reset();
    }
    block_count_ = 0;

    if (write_ticket_.valid() && write_port_) {
        (void)write_port_->abandon(write_ticket_);
    }
    write_ticket_ = {};
}

void ReportSignalStoreService::clear_operation() {
    release_io();
    track_ = {};
    level_ = ReportSignalStoreLevel::Raw;
    range_ = {};
    slot_ = 0;
    raw_ = nullptr;
    for (size_t i = 0; i < MaxWriteBatchBlocks; ++i) {
        raw_blocks_[i] = nullptr;
    }
    block_count_ = 0;
    existing_file_ = false;
    write_header_ = true;
    write_window_ = {0, REPORT_SIGNAL_STORE_BLOCK_MS};
    read_offset_ = 0;
    read_low_byte_ = 0;
    bundle_.reset();
    published_metadata_ = {};
    write_ticket_ = {};
    operation_generation_ = 0;
    lane_ = StorageAtomicWriteLane::Maintenance;
}

void ReportSignalStoreService::reset() {
    cancel();
    clear_operation();
    phase_ = Phase::Idle;
    status_ = {};
}

ReportSignalStoreMetadata ReportSignalStoreService::take_published_metadata() {
    if (phase_ != Phase::Ready) return {};
    auto published = std::move(published_metadata_);
    published_metadata_ = {};
    return published;
}

}  // namespace aircannect
