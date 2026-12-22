#include "resmed_firmware_preparer.h"

#include <algorithm>
#include <memory>
#include <new>
#include <string.h>

#include "as11_device_service.h"
#include "background_operation_control.h"
#include "debug_log.h"
#include "large_byte_buffer.h"
#include "memory_manager.h"
#include "storage_path_port.h"
#include "storage_stream_port.h"
#include "storage_stream_reader.h"
#include "storage_upload_port.h"
#include "string_util.h"

namespace aircannect {
namespace {

// Includes waiting for a previous device query and RPC queue admission.
constexpr uint32_t BootloaderReadTimeoutMs = 30000;
constexpr uint32_t PrepareNoProgressTimeoutMs = 5UL * 60UL * 1000UL;
constexpr uint32_t UploadWaitTimeoutMs = 2UL * 60UL * 1000UL;
constexpr uint32_t CleanupWaitTimeoutMs = 5000;

bool deadline_reached(uint32_t started_ms, uint32_t timeout_ms) {
    return static_cast<uint32_t>(millis() - started_ms) >= timeout_ms;
}

const char *path_filename(const char *path) {
    if (!path) return "firmware";

    const char *slash = strrchr(path, '/');
    return slash && slash[1] ? slash + 1 : path;
}

}  // namespace

const char *resmed_firmware_prepare_state_name(
    ResmedFirmwarePrepareState state) {
    switch (state) {
        case ResmedFirmwarePrepareState::Idle: return "idle";
        case ResmedFirmwarePrepareState::Queued: return "queued";
        case ResmedFirmwarePrepareState::Inspecting: return "inspecting";
        case ResmedFirmwarePrepareState::Converting: return "converting";
        case ResmedFirmwarePrepareState::Publishing: return "publishing";
        case ResmedFirmwarePrepareState::Ready: return "ready";
        case ResmedFirmwarePrepareState::Cancelled: return "cancelled";
        case ResmedFirmwarePrepareState::Error: return "error";
    }
    return "unknown";
}

struct ResmedFirmwarePreparer::ColdState {
    As11DeviceService &device;
    RpcRequestPort &rpc;
    const String &digest_hex;

    Request request{};
    ResmedPreparedFirmware result{};
    ResmedFirmwarePrepareStatus status{};
    Device snapshot{};
    bool waiting_for_bootloader = false;
    bool result_pending = false;
};

ResmedFirmwarePreparer::~ResmedFirmwarePreparer() {
    cancel_requested_.store(true, std::memory_order_release);
    if (mutex_ && !task_) {
        if (cold_) {
            cold_->~ColdState();
            Memory::free(cold_);
            cold_ = nullptr;
        }
        vSemaphoreDelete(mutex_);
    }
}

bool ResmedFirmwarePreparer::begin(StorageStreamPort &stream_port,
                                   StorageUploadPort &upload_port,
                                   StoragePathPort &path_port,
                                   As11DeviceService &device,
                                   RpcRequestPort &rpc,
                                   const String &digest_hex) {
    if (mutex_ && cold_) return true;

    if (!mutex_) mutex_ = xSemaphoreCreateMutex();
    if (!mutex_) return false;

    void *memory = Memory::alloc_large(sizeof(ColdState), false);
    if (!memory) {
        Log::logf(CAT_OTA, LOG_ERROR,
                  "[RESMED] firmware preparer state allocation failed\n");
        return false;
    }

    cold_ = new (memory) ColdState{device, rpc, digest_hex};

    stream_port_ = &stream_port;
    upload_port_ = &upload_port;
    path_port_ = &path_port;
    return true;
}

bool ResmedFirmwarePreparer::request(const char *path,
                                     const char *filename,
                                     bool transient_source,
                                     ResmedFirmwareTarget target,
                                     ResmedFirmwareInstallTransport transport) {
    return enqueue(path, filename, transient_source, target, transport, {});
}

bool ResmedFirmwarePreparer::request_bootloader(
    const char *path, std::shared_ptr<const LargeByteBuffer> bytes) {
    if (!bytes) return false;

    return enqueue(path, nullptr, false, ResmedFirmwareTarget::Fgbl,
                   ResmedFirmwareInstallTransport::Rpc, std::move(bytes));
}

bool ResmedFirmwarePreparer::enqueue(
    const char *path, const char *filename, bool transient_source,
    ResmedFirmwareTarget target, ResmedFirmwareInstallTransport transport,
    std::shared_ptr<const LargeByteBuffer> bootloader) {
    if (!cold_ || !path || !stream_port_ || !upload_port_ || !path_port_ ||
        !storage_user_path_valid(path) || !lock(100)) {
        return false;
    }
    if (storage_suspended_.load() || task_ || cold_->result_pending || therapy_active_.load() ||
        ota_install_active_.load()) {
        unlock();
        return false;
    }

    cold_->request = {};
    copy_cstr(cold_->request.path, sizeof(cold_->request.path), path);
    copy_cstr(cold_->request.filename, sizeof(cold_->request.filename),
              filename && filename[0] ? filename : path_filename(path));
    cold_->request.bootloader = std::move(bootloader);
    cold_->request.transient_source = transient_source;
    cold_->request.target = target;
    cold_->request.transport = transport;

    cold_->result = {};
    cold_->status = {};
    cold_->status.state = ResmedFirmwarePrepareState::Queued;
    copy_cstr(cold_->status.source_path, sizeof(cold_->status.source_path), path);
    copy_cstr(cold_->status.filename, sizeof(cold_->status.filename),
              cold_->request.filename);
    copy_cstr(cold_->status.target, sizeof(cold_->status.target),
              resmed_firmware_target_code(target));
    cancel_requested_.store(false, std::memory_order_release);

    const BaseType_t created = xTaskCreatePinnedToCore(
        task_entry, "resmed_prep", AC_RESMED_PREPARE_TASK_STACK, this,
        AC_RESMED_PREPARE_TASK_PRIORITY, &task_,
        AC_RESMED_PREPARE_TASK_CORE);
    if (created != pdPASS) {
        cold_->request = {};
        task_ = nullptr;
        cold_->status.state = ResmedFirmwarePrepareState::Error;
        copy_cstr(cold_->status.error, sizeof(cold_->status.error),
                  "prepare_task_alloc_failed");
        unlock();
        return false;
    }

    const As11DeviceState &state = cold_->device.state();
    cold_->waiting_for_bootloader =
        transport == ResmedFirmwareInstallTransport::Rpc &&
        state.model() == ResmedDeviceModel::AirSense11 && state.available();
    if (cold_->waiting_for_bootloader) {
        cold_->device.refresh_bootloader(cold_->rpc, millis());
    }

    Device &snapshot = cold_->snapshot;
    copy_cstr(snapshot.identifier, sizeof(snapshot.identifier),
              state.software_identifier().c_str());
    copy_cstr(snapshot.digest_hex, sizeof(snapshot.digest_hex),
              cold_->digest_hex.c_str());
    snapshot.boot_revision = state.bootloader_revision();
    snapshot.boot = state.bootloader();

    if (!cold_->waiting_for_bootloader) xTaskNotifyGive(task_);
    unlock();
    Log::logf(CAT_OTA, LOG_INFO,
              "[RESMED] firmware preparation queued transport=%s target=%s "
              "path=%s\n",
              resmed_firmware_install_transport_name(transport),
              resmed_firmware_target_code(target), path);
    return true;
}

void ResmedFirmwarePreparer::cancel() {
    cancel_requested_.store(true, std::memory_order_release);

    if (!cold_ || !lock(0)) return;
    if (!task_ && !cold_->result_pending) {
        cold_->request = {};
        cold_->result = {};
        cold_->status = {};
        cancel_requested_.store(false, std::memory_order_release);
    }
    unlock();
}

bool ResmedFirmwarePreparer::set_storage_suspended(bool suspended) {
    storage_suspended_.store(suspended);
    if (!suspended || !cold_) return true;
    if (!lock(0)) return false;

    const bool idle = task_ == nullptr;
    if (idle) {
        cold_->result_pending = false;
        cold_->request = {};
        cold_->result = {};
        cold_->status = {};
    }
    unlock();
    return idle;
}

void ResmedFirmwarePreparer::publish_activity(
    const ActivitySnapshot &activity) {
    therapy_active_.store(activity.therapy_active,
                          std::memory_order_release);
    ota_install_active_.store(activity.ota_install_active,
                              std::memory_order_release);
}

void ResmedFirmwarePreparer::poll() {
    if (!cold_ || !lock(0)) return;

    if (task_ || cold_->result_pending) check_device_locked();
    unlock();
}

void ResmedFirmwarePreparer::check_device_locked() {
    const As11DeviceState &state = cold_->device.state();
    Device &snapshot = cold_->snapshot;
    const uint32_t revision = state.bootloader_revision();
    const char *digest_hex = cold_->digest_hex.c_str();

    // refresh_bootloader invalidated the old result before the snapshot.
    // Only its completion may advance the revision during preparation.
    const bool completed = cold_->waiting_for_bootloader &&
        revision == snapshot.boot_revision + 1 && state.bootloader().queried;

    if ((revision != snapshot.boot_revision && !completed) ||
        strcmp(snapshot.identifier, state.software_identifier().c_str()) ||
        strcmp(snapshot.digest_hex, digest_hex ? digest_hex : "")) {
        cancel_requested_.store(true, std::memory_order_release);
    }

    if (!cold_->waiting_for_bootloader) return;
    if (should_abort()) {
        cancel_requested_.store(true, std::memory_order_release);
    } else if (completed) {
        snapshot.boot_revision = revision;
        snapshot.boot = state.bootloader();
    } else {
        return;
    }

    cold_->waiting_for_bootloader = false;
    xTaskNotifyGive(task_);
}

bool ResmedFirmwarePreparer::active() const {
    if (!cold_) return false;
    if (!lock()) return true;

    const bool result = task_ || cold_->result_pending || cold_->status.active();
    unlock();
    return result;
}

ResmedFirmwarePrepareStatus ResmedFirmwarePreparer::status() const {
    if (!cold_ || !lock()) return {};

    const ResmedFirmwarePrepareStatus result = cold_->status;
    unlock();
    return result;
}

bool ResmedFirmwarePreparer::take_result(ResmedPreparedFirmware &result,
                                         bool &cancelled) {
    if (!cold_ || !lock()) return false;
    if (!cold_->result_pending) {
        unlock();
        return false;
    }

    check_device_locked();
    result = cold_->result;
    cancelled = cancel_requested_.load(std::memory_order_acquire);
    cold_->result = {};
    cold_->result_pending = false;
    cold_->request = {};
    cold_->status = {};
    cancel_requested_.store(false, std::memory_order_release);
    unlock();
    return true;
}

void ResmedFirmwarePreparer::task_entry(void *context) {
    ResmedFirmwarePreparer *preparer =
        static_cast<ResmedFirmwarePreparer *>(context);
    if (preparer) preparer->run();
    vTaskDelete(nullptr);
}

bool ResmedFirmwarePreparer::operation_should_abort(void *context) {
    const ResmedFirmwarePreparer *preparer =
        static_cast<const ResmedFirmwarePreparer *>(context);
    return !preparer || preparer->should_abort();
}

void ResmedFirmwarePreparer::run() {
    const bool ready = ulTaskNotifyTake(
        pdTRUE, pdMS_TO_TICKS(BootloaderReadTimeoutMs)) != 0;

    Request request;
    if (!lock(100)) {
        finish_task(ResmedFirmwarePrepareState::Error,
                    "prepare_lock_failed", nullptr);
        return;
    }
    request = std::move(cold_->request);
    request.device = cold_->snapshot;
    cold_->waiting_for_bootloader = false;
    unlock();

    char error[AC_STORAGE_ERROR_MAX] = {};
    ResmedFirmwareImageInfo info;
    if (!ready) copy_cstr(error, sizeof(error), "boot_info_timeout");
    if (!ready || should_abort() ||
        !inspect_source(request, info, error, sizeof(error))) {
        if (request.transient_source) cleanup_path(request.path);
        finish_task(should_abort()
                        ? ResmedFirmwarePrepareState::Cancelled
                        : ResmedFirmwarePrepareState::Error,
                    error[0] ? error : "image_inspection_failed", nullptr);
        return;
    }

    ResmedPreparedFirmware result;
    result.image = info;
    copy_cstr(result.source_path, sizeof(result.source_path), request.path);
    copy_cstr(result.filename, sizeof(result.filename), request.filename);
    result.cleanup_source = request.transient_source;
    result.transport = request.transport;

    if (request.transport == ResmedFirmwareInstallTransport::Service) {
        if (!info.service_payload_valid()) {
            if (request.transient_source) cleanup_path(request.path);
            finish_task(ResmedFirmwarePrepareState::Error,
                        "service_image_not_contiguous", nullptr);
            return;
        }

        copy_cstr(result.path, sizeof(result.path), request.path);
    } else if (info.kind == ResmedFirmwareImageKind::Raw) {
        if (!convert_raw(request, info, error, sizeof(error))) {
            if (request.transient_source) cleanup_path(request.path);
            cleanup_path(AC_RESMED_OTA_STAGED_PATH);
            finish_task(should_abort()
                            ? ResmedFirmwarePrepareState::Cancelled
                            : ResmedFirmwarePrepareState::Error,
                        error[0] ? error : "image_conversion_failed",
                        nullptr);
            return;
        }

        copy_cstr(result.path, sizeof(result.path),
                  AC_RESMED_OTA_STAGED_PATH);
        result.cleanup_prepared = true;
    } else {
        copy_cstr(result.path, sizeof(result.path), request.path);
    }

    // The published file is contiguous; the conversion plan is no longer needed.
    result.image.segment_plan.reset();
    finish_task(ResmedFirmwarePrepareState::Ready, nullptr, &result);
    const uint64_t install_size =
        request.transport == ResmedFirmwareInstallTransport::Service
            ? info.service_payload_size
            : info.prepared_size;
    Log::logf(CAT_OTA, LOG_INFO,
              "[RESMED] firmware ready transport=%s kind=%s target=%s "
              "bytes=%u path=%s\n",
              resmed_firmware_install_transport_name(request.transport),
              resmed_firmware_image_kind_name(info.kind), info.target,
              static_cast<unsigned>(install_size), result.path);
}

bool ResmedFirmwarePreparer::inspect_source(
    const Request &request,
    ResmedFirmwareImageInfo &info,
    char *error,
    size_t error_size) {
    publish_state(ResmedFirmwarePrepareState::Inspecting);

    StorageStreamCommand command;
    command.path = request.path;
    command.lane = StorageStreamLane::Foreground;
    command.verification = StorageStreamVerification::None;

    StorageStreamReader reader;
    reader.configure(*stream_port_, command);
    BackgroundOperationControl operation;
    operation.started_ms = millis();
    operation.timeout_ms = PrepareNoProgressTimeoutMs;
    operation.timeout_policy = BackgroundOperationTimeoutPolicy::NoProgress;
    operation.should_abort = operation_should_abort;
    operation.ctx = this;
    if (!request.bootloader && !reader.open(operation, error, error_size)) return false;
    operation.note_progress(millis());

    const uint64_t input_size = request.bootloader ? request.bootloader->size() : reader.size();
    if (input_size == 0 || input_size > AC_RESMED_OTA_MAX_FILE_BYTES) {
        copy_cstr(error, error_size, "bad_image_size");
        reader.close(false);
        return false;
    }

    ResmedFirmwareInspector inspector;
    if (!inspector.begin(input_size, request.filename,
                         request.device.identifier, request.target,
                         request.transport)) {
        copy_cstr(error, error_size, inspector.error());
        reader.close(false);
        return false;
    }

    if (request.bootloader) {
        if (!inspector.consume(0, request.bootloader->data(), input_size)) {
            copy_cstr(error, error_size, inspector.error());
            return false;
        }
    } else {
        std::unique_ptr<LargeByteBuffer> scratch =
            LargeByteBuffer::allocate(AC_RESMED_PREPARE_CHUNK_BYTES);
        if (!scratch) {
            copy_cstr(error, error_size, "prepare_buffer_alloc_failed");
            reader.close(false);
            return false;
        }

        uint64_t offset = 0;
        while (offset < input_size) {
            const size_t wanted = static_cast<size_t>(std::min<uint64_t>(
                scratch->size(), input_size - offset));
            if (!reader.read_exact(scratch->data(), wanted, operation,
                                   error, error_size) ||
                !inspector.consume(offset, scratch->data(), wanted)) {
                if (!error[0]) copy_cstr(error, error_size, inspector.error());
                reader.close(false);
                return false;
            }
            operation.note_progress(millis());

            offset += wanted;
            publish_state(ResmedFirmwarePrepareState::Inspecting,
                          input_size, offset);
        }
        reader.close(true);
    }

    if (!inspector.finish() ||
        !inspector.match_device(request.device.boot, request.device.digest_hex)) {
        copy_cstr(error, error_size, inspector.error());
        return false;
    }

    if (request.bootloader && inspector.info().kind != ResmedFirmwareImageKind::Raw) {
        copy_cstr(error, error_size, "invalid_bootloader_image");
        return false;
    }

    info = inspector.info();
    publish_state(ResmedFirmwarePrepareState::Inspecting,
                  input_size, input_size, info.target);
    return true;
}

bool ResmedFirmwarePreparer::convert_raw(
    const Request &request,
    const ResmedFirmwareImageInfo &info,
    char *error,
    size_t error_size) {
    publish_state(ResmedFirmwarePrepareState::Converting,
                  info.prepared_size, 0, info.target);

    generation_++;
    if (generation_ == 0) generation_++;

    StorageUploadStartCommand start;
    start.path = AC_RESMED_OTA_STAGED_PATH;
    start.total_size = info.prepared_size;
    start.free_reserve_bytes = AC_RESMED_OTA_STORAGE_MARGIN_BYTES;
    start.conflict = StorageUploadConflict::Replace;
    start.generation = generation_;

    const StorageUploadStartResult started = upload_port_->start(start);
    if (!started.accepted()) {
        copy_cstr(error, error_size,
                  started.error[0] ? started.error : "upload_busy");
        return false;
    }
    const uint32_t upload_id = started.id;

    if (!wait_for_upload(upload_id, 0, false, error, error_size)) {
        (void)upload_port_->cancel(upload_id);
        return false;
    }

    const size_t prefix_size = resmed_raw_abc_prefix_size(info);
    std::unique_ptr<LargeByteBuffer> prefix =
        LargeByteBuffer::allocate(prefix_size);
    if (!prefix || !resmed_build_raw_abc_prefix(
                       info, prefix->data(), prefix->size()) ||
        !submit_upload_chunk(upload_id, 0, prefix->data(), prefix->size(),
                             error, error_size)) {
        (void)upload_port_->cancel(upload_id);
        return false;
    }

    // Stage the exact immutable sector shown in the confirmation dialog.
    if (request.bootloader) {
        if (!submit_owned_chunk(upload_id, prefix_size, request.bootloader,
                                error, error_size)) {
            (void)upload_port_->cancel(upload_id);
            return false;
        }

        return wait_for_upload(upload_id, info.prepared_size, true, error, error_size);
    }

    StorageStreamCommand command;
    command.path = request.path;
    command.lane = StorageStreamLane::Foreground;
    command.verification = StorageStreamVerification::None;

    StorageStreamReader reader;
    reader.configure(*stream_port_, command);
    BackgroundOperationControl operation;
    operation.started_ms = millis();
    operation.timeout_ms = PrepareNoProgressTimeoutMs;
    operation.timeout_policy = BackgroundOperationTimeoutPolicy::NoProgress;
    operation.should_abort = operation_should_abort;
    operation.ctx = this;
    if (!reader.open(operation, error, error_size)) {
        (void)upload_port_->cancel(upload_id);
        return false;
    }
    operation.note_progress(millis());

    std::unique_ptr<LargeByteBuffer> scratch =
        LargeByteBuffer::allocate(AC_RESMED_PREPARE_CHUNK_BYTES);
    if (!scratch) {
        copy_cstr(error, error_size, "prepare_buffer_alloc_failed");
        reader.close(false);
        (void)upload_port_->cancel(upload_id);
        return false;
    }

    uint64_t input_offset = 0;
    uint64_t output_offset = prefix_size;
    size_t segment_index = 0;
    const ResmedFirmwareSegmentPlan *plan = info.segment_plan.get();
    const size_t segment_count = plan ? plan->count : 1;

    while (input_offset < info.input_size) {
        const size_t wanted = static_cast<size_t>(std::min<uint64_t>(
            scratch->size(), info.input_size - input_offset));
        if (!reader.read_exact(scratch->data(), wanted, operation,
                               error, error_size)) {
            reader.close(false);
            (void)upload_port_->cancel(upload_id);
            return false;
        }
        operation.note_progress(millis());

        const uint64_t chunk_end = input_offset + wanted;
        while (segment_index < segment_count) {
            const ResmedFirmwareSegment implicit_segment = {
                static_cast<uint32_t>(info.payload_size), info.flash_start};
            const ResmedFirmwareSegment &segment = plan
                ? plan->entries[segment_index].segment
                : implicit_segment;
            const uint64_t segment_start =
                info.source_offset +
                static_cast<uint64_t>(segment.flash_start - info.flash_start);
            const uint64_t segment_end = segment_start + segment.length;
            if (segment_end <= input_offset) {
                segment_index++;
                continue;
            }
            if (segment_start >= chunk_end) break;

            const uint64_t copy_start = std::max(input_offset, segment_start);
            const uint64_t copy_end = std::min(chunk_end, segment_end);
            const size_t data_offset =
                static_cast<size_t>(copy_start - input_offset);
            const size_t length =
                static_cast<size_t>(copy_end - copy_start);
            if (!submit_upload_chunk(upload_id, output_offset,
                                     scratch->data() + data_offset, length,
                                     error, error_size)) {
                reader.close(false);
                (void)upload_port_->cancel(upload_id);
                return false;
            }
            output_offset += length;
            operation.note_progress(millis());
            publish_state(ResmedFirmwarePrepareState::Converting,
                          info.prepared_size, output_offset, info.target);

            if (copy_end >= segment_end) segment_index++;
            else break;
        }
        input_offset = chunk_end;
    }
    reader.close(true);

    if (output_offset != info.prepared_size) {
        copy_cstr(error, error_size, "converted_size_mismatch");
        (void)upload_port_->cancel(upload_id);
        return false;
    }

    publish_state(ResmedFirmwarePrepareState::Publishing,
                  info.prepared_size, info.prepared_size, info.target);
    return wait_for_upload(upload_id, info.prepared_size, true,
                           error, error_size);
}

bool ResmedFirmwarePreparer::submit_upload_chunk(
    uint32_t upload_id,
    uint64_t offset,
    const uint8_t *data,
    size_t length,
    char *error,
    size_t error_size) {
    if (!data || length == 0 ||
        length > AC_STORAGE_UPLOAD_CHUNK_BYTES) {
        copy_cstr(error, error_size, "invalid_output_chunk");
        return false;
    }

    std::unique_ptr<LargeByteBuffer> owned =
        LargeByteBuffer::allocate(length);
    if (!owned) {
        copy_cstr(error, error_size, "output_chunk_alloc_failed");
        return false;
    }
    memcpy(owned->data(), data, length);

    return submit_owned_chunk(upload_id, offset, LargeByteBuffer::freeze(std::move(owned)),
                              error, error_size);
}

bool ResmedFirmwarePreparer::submit_owned_chunk(
    uint32_t upload_id, uint64_t offset, std::shared_ptr<const LargeByteBuffer> bytes,
    char *error, size_t error_size) {
    const size_t length = bytes->size();
    StorageUploadChunkCommand command;
    command.id = upload_id;
    command.offset = offset;
    command.bytes = std::move(bytes);
    const StorageUploadChunkResult submitted = upload_port_->submit(command);
    if (!submitted.accepted()) {
        copy_cstr(error, error_size,
                  submitted.error[0] ? submitted.error
                                     : "output_chunk_rejected");
        return false;
    }

    return wait_for_upload(upload_id, offset + length, false,
                           error, error_size);
}

bool ResmedFirmwarePreparer::wait_for_upload(
    uint32_t upload_id,
    uint64_t committed_bytes,
    bool terminal,
    char *error,
    size_t error_size) {
    const uint32_t started_ms = millis();
    while (!should_abort() &&
           !deadline_reached(started_ms, UploadWaitTimeoutMs)) {
        StorageUploadStatus status;
        const StorageUploadStatusRead read =
            upload_port_->status(upload_id, status);
        if (read == StorageUploadStatusRead::Busy) {
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        if (read == StorageUploadStatusRead::NotFound) {
            copy_cstr(error, error_size, "upload_status_failed");
            return false;
        }
        if (status.state == StorageUploadState::Error ||
            status.state == StorageUploadState::Cancelled) {
            copy_cstr(error, error_size,
                      status.error[0] ? status.error : "upload_cancelled");
            return false;
        }
        if (terminal && status.state == StorageUploadState::Done) return true;
        if (!terminal && status.committed_bytes >= committed_bytes &&
            (status.state == StorageUploadState::Ready ||
             status.state == StorageUploadState::Done)) {
            return true;
        }

        vTaskDelay(pdMS_TO_TICKS(2));
    }

    copy_cstr(error, error_size,
              should_abort() ? "prepare_cancelled" : "upload_timeout");
    return false;
}

void ResmedFirmwarePreparer::cleanup_path(const char *path) {
    if (!path_port_ || !path || !path[0]) return;

    generation_++;
    if (generation_ == 0) generation_++;

    StoragePathCommand command;
    command.operation = StoragePathOperation::Remove;
    command.source = path;
    command.generation = generation_;
    const OperationSubmission submitted = path_port_->request(command);
    if (!submitted.accepted()) return;

    const uint32_t started_ms = millis();
    StoragePathCompletion completion;
    while (!deadline_reached(started_ms, CleanupWaitTimeoutMs)) {
        if (path_port_->take_completion(submitted.ticket, completion)) return;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    (void)path_port_->abandon(submitted.ticket);
}

bool ResmedFirmwarePreparer::should_abort() const {
    return storage_suspended_.load() ||
           cancel_requested_.load(std::memory_order_acquire) ||
           therapy_active_.load(std::memory_order_acquire) ||
           ota_install_active_.load(std::memory_order_acquire);
}

bool ResmedFirmwarePreparer::lock(uint32_t timeout_ms) const {
    return mutex_ &&
           xSemaphoreTake(mutex_, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void ResmedFirmwarePreparer::unlock() const {
    if (mutex_) xSemaphoreGive(mutex_);
}

void ResmedFirmwarePreparer::publish_state(
    ResmedFirmwarePrepareState state,
    uint64_t total_bytes,
    uint64_t processed_bytes,
    const char *target,
    const char *error) {
    if (!cold_ || !lock()) return;

    cold_->status.state = state;
    cold_->status.total_bytes = total_bytes;
    cold_->status.processed_bytes = processed_bytes;
    cold_->status.progress_percent = total_bytes == 0
        ? 0
        : static_cast<uint8_t>(std::min<uint64_t>(
              100, (processed_bytes * 100) / total_bytes));
    if (target) copy_cstr(cold_->status.target, sizeof(cold_->status.target), target);
    copy_cstr(cold_->status.error, sizeof(cold_->status.error), error);
    unlock();
}

void ResmedFirmwarePreparer::finish_task(
    ResmedFirmwarePrepareState state,
    const char *error,
    const ResmedPreparedFirmware *result) {
    if (!cold_ || !lock(100)) return;

    if (state == ResmedFirmwarePrepareState::Cancelled && !result) {
        cold_->request = {};
        cold_->result = {};
        cold_->status = {};
        cancel_requested_.store(false, std::memory_order_release);
        task_ = nullptr;
        unlock();
        return;
    }

    cold_->status.state = state;
    copy_cstr(cold_->status.error, sizeof(cold_->status.error), error);
    if (result) {
        cold_->result = *result;
        cold_->result_pending = true;
        cold_->status.total_bytes = result->image.prepared_size;
        cold_->status.processed_bytes = result->image.prepared_size;
        cold_->status.progress_percent = 100;
        copy_cstr(cold_->status.target, sizeof(cold_->status.target),
                  result->image.target);
    }
    task_ = nullptr;
    unlock();
}

}  // namespace aircannect
