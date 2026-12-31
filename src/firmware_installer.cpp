#include "firmware_installer.h"
#include "storage_usb.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include <esp_err.h>
#include <esp_freertos_hooks.h>
#include <miniz.h>
#include <nvs.h>

#include "debug_log.h"
#include "flash_partition_update.h"
#include "large_object.h"
#include "memory_manager.h"

namespace aircannect {
namespace {

static constexpr size_t kWriteChunkBytes = 4096;
static constexpr size_t kEraseChunkBytes = 64 * 1024;
static constexpr uint32_t kPreparedTtlMs = 60000;
// Allow AsyncTCP's 5 s ACK timeout to close the upload before the fallback reboot.
static constexpr uint32_t kHttpResponseRebootTimeoutMs = 10000;

constexpr const char *FlashNamespace = "ac_flash";
constexpr const char *ExpansionFailed = "expand_failed";

bool expansion_allowed_on_boot() {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(FlashNamespace, NVS_READONLY, &handle);
    uint8_t failed = 0;
    if (err == ESP_OK) {
        err = nvs_get_u8(handle, ExpansionFailed, &failed);
        nvs_close(handle);
    }

    if (err == ESP_ERR_NVS_NOT_FOUND) return true;
    if (err == ESP_OK && !failed) return true;
    Log::logf(CAT_GENERAL, LOG_WARN,
              "[FLASH] automatic expansion disabled; check flash status (%s)\n",
              failed ? "previous failure" : esp_err_to_name(err));
    return false;
}

void record_expansion_failure(bool failed) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(FlashNamespace, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, ExpansionFailed, failed);
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }

    if (err != ESP_OK) {
        Log::logf(CAT_GENERAL, LOG_ERROR, "[FLASH] saving expansion state failed: %s\n",
                  esp_err_to_name(err));
    }
}

std::atomic<uint32_t> idle0_generation{0};

bool observe_idle0() {
    idle0_generation.fetch_add(1, std::memory_order_relaxed);
    return true;
}

}  // namespace

const char *ota_upload_encoding_name(OtaUploadEncoding encoding) {
    switch (encoding) {
        case OtaUploadEncoding::Auto: return "auto";
        case OtaUploadEncoding::Zlib: return "zlib";
        case OtaUploadEncoding::Plain:
        default: return "plain";
    }
}

bool parse_ota_upload_encoding(const char *value, OtaUploadEncoding &out) {
    if (!value || !*value || strcmp(value, "auto") == 0) {
        out = OtaUploadEncoding::Auto;
        return true;
    }
    if (strcmp(value, "plain") == 0) {
        out = OtaUploadEncoding::Plain;
        return true;
    }
    if (strcmp(value, "zlib") == 0) {
        out = OtaUploadEncoding::Zlib;
        return true;
    }
    return false;
}

const char *firmware_install_source_name(FirmwareInstallSource source) {
    switch (source) {
        case FirmwareInstallSource::HttpUpload: return "http_upload";
        case FirmwareInstallSource::Url: return "url";
        case FirmwareInstallSource::PartitionTable: return "partition_table";
        case FirmwareInstallSource::None:
        default: return "none";
    }
}

void FirmwareInstaller::begin(uint32_t boot_id, bool migrate_xiao) {
    if (!mutex_) mutex_ = xSemaphoreCreateRecursiveMutex();

    status_.boot_id = boot_id;
    last_upload_id_ = boot_id;
    const auto *running = esp_ota_get_running_partition();
    if (running) status_.running_partition = running->label;
    esp_ota_mark_app_valid_cancel_rollback();

    // Only a candidate. Validate the actual chip, bootloader and entire
    // partition table after the normal OTA preparation has completed.
    status_.expansion_pending = migrate_xiao && running && running->size == 0x3f0000 &&
                                expansion_allowed_on_boot();
}

void FirmwareInstaller::poll(bool reboot_allowed, bool therapy_active, bool migration_allowed) {
    if (!lock()) return;

    if (status_.expansion_pending && migration_allowed && !therapy_active &&
        !source_blocked_locked()) {
        queue_partition_locked(PartitionOperation::Expand16MiB, true);
    }

    const uint32_t now = millis();
    if (status_.source == FirmwareInstallSource::PartitionTable) {
        if (therapy_active && (status_.prepare_pending || status_.prepared)) {
            abort("therapy_active");
        } else if (status_.prepare_pending &&
                   static_cast<uint32_t>(now - prepare_started_ms_) >=
                       kPreparedTtlMs) {
            abort("partition_prepare_timeout");
        } else if (status_.prepared) {
            poll_partition_update();
        }
    }

    const bool reboot_due =
        reboot_at_ms_ && static_cast<int32_t>(now - reboot_at_ms_) >= 0;
    reboot_allowed |= force_reboot_;
    bool log_reboot_wait = false;
    if (reboot_due && !reboot_allowed && !reboot_wait_logged_) {
        reboot_wait_logged_ = true;
        log_reboot_wait = true;
    }

    if (reboot_due && reboot_allowed) {
        const RebootPreparation prepare = reboot_preparation_;
        void *context = reboot_preparation_context_;
        unlock();

        if (prepare && !prepare(context)) {
            if (lock()) {
                reboot_preparation_ = nullptr;
                reboot_preparation_context_ = nullptr;
                reboot_at_ms_ = 0;
                status_.reboot_pending = false;
                set_error_locked("reboot_preparation_failed");
                unlock();
            }
            return;
        }

        Log::logf(CAT_OTA, LOG_INFO, "rebooting\n");
        delay(50);
        ESP.restart();
        return;
    }

    if (status_.prepared && prepared_at_ms_ &&
        static_cast<int32_t>(now - prepared_at_ms_) >=
            static_cast<int32_t>(kPreparedTtlMs)) {
        const FirmwareInstallSource source = status_.source;

        if (source == FirmwareInstallSource::PartitionTable) {
            finish_partition_operation("ota_prepare_expired");
        }
        clear_install_state_locked();
        set_error_locked("ota_prepare_expired");
        Log::logf(CAT_OTA, LOG_WARN,
                  "ESP OTA prepare expired source=%s\n",
                  firmware_install_source_name(source));
    }

    const bool write_timed_out =
        status_.writing && write_last_activity_ms_ &&
        static_cast<int32_t>(now - write_last_activity_ms_) >=
            static_cast<int32_t>(WriteIdleTimeoutSeconds * 1000);
    if (write_timed_out) abort("upload_timeout");
    unlock();

    if (log_reboot_wait) {
        Log::logf(CAT_OTA, LOG_INFO,
                  "reboot waiting for AS11 quiesce\n");
    }
}

bool FirmwareInstaller::request_partition(PartitionOperation operation,
                                          bool &already_exists) {
    already_exists = false;
    if (!lock()) return false;

    if (const char *blocked = source_blocked_locked()) {
        set_error_locked(blocked);
        unlock();
        return false;
    }

    // This uses the SDK's already-loaded table; direct flash reads wait for
    // preparation too, since they also disable cache and enter IPC.
    already_exists = operation == PartitionOperation::CreateCoredump && esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP,
        nullptr) != nullptr;
    if (already_exists) {
        unlock();
        return true;
    }

    // Only a new console request supersedes an uncollected console result.
    partition_result_ = {};
    partition_result_ready_ = false;
    queue_partition_locked(operation, false);
    unlock();
    return true;
}

void FirmwareInstaller::queue_partition_locked(PartitionOperation operation, bool automatic) {
    clear_install_state_locked();
    partition_operation_ = operation;
    automatic_expansion_ = automatic;
    status_.upload_id = 0;
    status_.last_error = "";
    status_.source = FirmwareInstallSource::PartitionTable;
    status_.prepare_pending = true;

    const bool expand = operation == PartitionOperation::Expand16MiB;
    if (expand) status_.expansion_pending = false;
    status_.partition = expand ? "flash_expansion" : "partition_table";
    prepare_started_ms_ = millis();
    Log::logf(CAT_GENERAL, LOG_INFO, "[FLASH] partition %s queued\n",
              operation == PartitionOperation::Inspect ? "inspection" :
              operation == PartitionOperation::Expand16MiB ? "expansion" : "create");
}

void FirmwareInstaller::poll_partition_update() {
    if (!partition_update_) {
        const auto operation = partition_operation_;
        // Give the existing OTA event time to reach the browser before a
        // bootloader write, which has no long staging phase of its own.
        if (operation == PartitionOperation::Expand16MiB &&
            static_cast<uint32_t>(millis() - prepare_started_ms_) < 3000) return;

        partition_update_ = LargeObject::create<FlashPartitionUpdate>();
        if (!partition_update_ ||
            !partition_update_->prepare(operation == PartitionOperation::Expand16MiB)) {
            abort(partition_update_ ? partition_update_->error() : "no_memory");
            return;
        }

        if (operation == PartitionOperation::Inspect || !partition_update_->change_required()) {
            finish_partition_operation(nullptr);
            clear_install_state_locked();
            return;
        }

        write_buffer_ = static_cast<uint8_t *>(Memory::alloc_dma(ESP_PARTITION_TABLE_SIZE));
        if (!write_buffer_) {
            abort("no_memory");
            return;
        }
    }

    // Stage at most one sector per poll while normal OTA admission stays held.
    if (partition_update_->staging()) {
        if (!partition_update_->stage_sector(write_buffer_)) {
            abort(partition_update_->error());
            return;
        }
        prepared_at_ms_ = millis();
        return;
    }

    status_.prepared = false;
    const bool installed = partition_update_->apply(write_buffer_);
    Memory::free(write_buffer_);
    write_buffer_ = nullptr;

    if (!installed) {
        const char *error = partition_update_->error();
        const bool safe = partition_update_->safe_to_reboot();
        finish_partition_operation(error);
        if (safe) {
            clear_install_state_locked();
        } else {
            // Retain the reservation: no new OTA and no automatic reboot.
            status_.source_reserved = true;
        }
        set_error_locked(error);
        Log::logf(CAT_GENERAL, LOG_ERROR,
                  "[FLASH] partition update failed error=%s\n", error);
        return;
    }

    const bool bootloader = partition_update_->updating_bootloader();
    finish_partition_operation(nullptr, true);
    status_.ready = true;
    status_.progress_percent = 100;
    status_.last_error = "";
    Log::logf(CAT_GENERAL, LOG_INFO, "[FLASH] %s updated; reboot scheduled\n",
              bootloader ? "bootloader" : "partition table");
    schedule_reboot(2000);
}

void FirmwareInstaller::finish_partition_operation(const char *error,
                                                   bool created) {
    const bool bootloader = created && partition_update_->updating_bootloader();
    if (automatic_expansion_) {
        automatic_expansion_ = false;
        if (error && !strcmp(error, "therapy_active")) {
            status_.expansion_pending = true;
        } else if (error && partition_update_ && strcmp(error, "no_memory") != 0) {
            record_expansion_failure(true);
        }

        // No console session will take this result.
        LargeObject::destroy(partition_update_);
        partition_update_ = nullptr;
        return;
    }

    if (bootloader) record_expansion_failure(false);
    partition_result_.operation = partition_operation_;
    partition_result_.created = created && !bootloader;
    partition_result_.bootloader_updated = bootloader;
    partition_result_.error = error ? error : "";
    partition_result_.inspection.reset(
        partition_update_, LargeObject::destroy<FlashPartitionUpdate>);
    partition_update_ = nullptr;
    partition_result_ready_ = true;
}

bool FirmwareInstaller::take_partition_result(PartitionOperationResult &result) {
    if (!lock()) return false;
    if (!partition_result_ready_) {
        unlock();
        return false;
    }

    result = std::move(partition_result_);
    partition_result_ready_ = false;
    unlock();
    return true;
}

bool FirmwareInstaller::reserve_source(FirmwareInstallSource source,
                                       OtaUploadEncoding encoding,
                                       size_t image_size,
                                       size_t wire_size, bool force) {
    if (source == FirmwareInstallSource::None) return false;

    if (!lock()) return false;
    if (status_.source_reserved && status_.source == source) {
        unlock();
        return true;
    }
    if (const char *blocked = source_blocked_locked(force)) {
        set_error_locked(blocked);
        unlock();
        return false;
    }

    // The browser needs the target and ID before the URL worker knows the size.
    if (!reserve_target_locked()) {
        unlock();
        return false;
    }

    status_.source = source;
    status_.encoding = encoding;
    status_.source_reserved = true;
    force_install_ = force;
    status_.total_size = image_size;
    status_.wire_total_size = wire_size;
    status_.last_error = "";
    unlock();
    return true;
}

bool FirmwareInstaller::owned_by(FirmwareInstallSource source) const {
    if (!lock()) return false;
    const bool active = status_.source_reserved || status_.prepare_pending ||
                        status_.prepared || status_.writing || status_.ready ||
                        status_.reboot_pending;
    const bool owned = status_.source == source && active;
    unlock();
    return owned;
}

bool FirmwareInstaller::reserve_target_locked() {
    clear_install_state_locked();
    status_.upload_id = next_upload_id_locked();
    partition_ = esp_ota_get_next_update_partition(nullptr);
    status_.partition_size = partition_ ? partition_->size : 0;
    if (!partition_) {
        set_error_locked("no_ota_partition");
        return false;
    }

    status_.partition = partition_->label;
    return true;
}

uint32_t FirmwareInstaller::next_upload_id_locked() {
    if (!++last_upload_id_) ++last_upload_id_;
    return last_upload_id_;
}

bool FirmwareInstaller::request_prepare(size_t image_size,
                                        OtaUploadEncoding encoding,
                                        size_t wire_size,
                                        FirmwareInstallSource source, bool force) {
    if (source == FirmwareInstallSource::None) {
        return false;
    }
    if (wire_size == 0) wire_size = image_size;

    if (!lock()) return false;

    const bool reserved_by_source =
        status_.source_reserved && status_.source == source;
    if (reserved_by_source) force = force_install_;
    const bool same_request =
        status_.source == source && force_install_ == force && prepared_image_size_ == image_size &&
        prepared_encoding_ == encoding && prepared_wire_size_ == wire_size;
    if (same_request && (status_.prepare_pending || status_.prepared)) {
        // The erase can be reused. A previous client cannot claim this upload.
        if (source == FirmwareInstallSource::HttpUpload) {
            status_.upload_id = next_upload_id_locked();
            status_.last_error = "";
        }
        unlock();
        return true;
    }

    const bool replace_http_prepare =
        status_.prepared && status_.source == FirmwareInstallSource::HttpUpload &&
        source == FirmwareInstallSource::HttpUpload && (force || !StorageUsb::suspended());
    const char *blocked = (reserved_by_source || replace_http_prepare)
        ? nullptr : source_blocked_locked(force);

    if (blocked) {
        set_error_locked(blocked);
        unlock();
        return false;
    }
    if (encoding == OtaUploadEncoding::Zlib && wire_size == 0) {
        set_error_locked("missing_wire_size");
        unlock();
        return false;
    }

    if (!reserved_by_source && !reserve_target_locked()) {
        unlock();
        return false;
    }

    force_install_ = force;
    status_.source_reserved = false;
    status_.source = source;
    status_.encoding = encoding;
    status_.prepare_pending = true;
    prepare_started_ms_ = millis();
    status_.total_size = image_size;
    status_.wire_total_size = wire_size;
    status_.last_error = "";
    prepared_image_size_ = image_size;
    prepared_wire_size_ = wire_size;
    prepared_encoding_ = encoding;

    if (image_size > partition_->size ||
        (encoding == OtaUploadEncoding::Plain && image_size == 0)) {
        abort(image_size ? "image_too_large" : "image_size_invalid");
        unlock();
        return false;
    }
    if (wire_size == 0) {
        clear_install_state_locked();
        set_error_locked("wire_size_invalid");
        unlock();
        return false;
    }

    const size_t sector = partition_->erase_size;
    erase_size_ = image_size
        ? ((image_size + sector - 1) / sector) * sector : partition_->size;
    if (force) Log::logf(CAT_OTA, LOG_WARN,
        "forced ESP update: not waiting for device traffic or pending recording writes\n");
    Log::logf(CAT_OTA, LOG_INFO,
              "ESP OTA prepare source=%s partition=%s image_size=%u "
              "encoding=%s wire_size=%u\n",
              firmware_install_source_name(source), partition_->label,
              static_cast<unsigned>(image_size),
              ota_upload_encoding_name(encoding),
              static_cast<unsigned>(wire_size));
    unlock();
    return true;
}

void FirmwareInstaller::poll_prepare(bool as11_quiesced,
                                     bool as11_quiesce_timed_out,
                                     bool oximetry_suspended) {
    if (!lock()) return;
    if (!status_.prepare_pending || status_.prepared) {
        unlock();
        return;
    }

    if (force_install_ || (as11_quiesced && oximetry_suspended)) {
        if (status_.source != FirmwareInstallSource::PartitionTable &&
            !erase_partition_step()) {
            unlock();
            return;
        }

        status_.prepare_pending = false;
        status_.prepared = true;
        prepared_at_ms_ = millis();
        Log::logf(CAT_OTA, LOG_INFO,
                  "ESP OTA prepared source=%s; AS11 quiesced=%u oximetry suspended=%u force=%u\n",
                  firmware_install_source_name(status_.source), as11_quiesced,
                  oximetry_suspended, force_install_);
        unlock();
        return;
    }

    const bool oximetry_timed_out = !oximetry_suspended &&
        static_cast<uint32_t>(millis() - prepare_started_ms_) >= kPreparedTtlMs;
    if (as11_quiesce_timed_out || oximetry_timed_out) {
        const FirmwareInstallSource source = status_.source;
        const char *error = as11_quiesce_timed_out
            ? "as11_quiesce_timeout" : "oximetry_suspend_timeout";

        if (source == FirmwareInstallSource::PartitionTable) {
            finish_partition_operation(error);
        }
        clear_install_state_locked();
        set_error_locked(error);
        Log::logf(CAT_OTA, LOG_ERROR,
                  "ESP OTA prepare failed source=%s error=%s\n",
                  firmware_install_source_name(source), error);
    }
    unlock();
}

bool FirmwareInstaller::erase_partition_step() {
    if (static_cast<uint32_t>(millis() - prepare_started_ms_) >= kPreparedTtlMs) {
        abort("ota_prepare_timeout");
        return false;
    }

    // The SDK's inter-erase yield does not guarantee IDLE0 gets CPU time.
    // Keep the hook for the process lifetime; it never refers to an installer.
    static const esp_err_t idle_hook_result =
        esp_register_freertos_idle_hook_for_cpu(observe_idle0, 0);

    if (idle_hook_result != ESP_OK) {
        abort("ota_idle_hook_failed");
        return false;
    }

    if (erase_offset_ != 0 &&
        idle0_generation.load(std::memory_order_relaxed) == erase_idle_generation_) {
        return false;
    }

    if (erase_offset_ == 0) {
        // Keep SDK admission and rollback handling, then release the temporary
        // writer while preparation erases the area in bounded steps.
        esp_err_t err = esp_ota_begin(partition_, OTA_WITH_SEQUENTIAL_WRITES,
                                     &ota_handle_);
        if (err != ESP_OK) {
            abort(esp_err_to_name(err));
            return false;
        }

        err = esp_ota_abort(ota_handle_);
        ota_handle_ = 0;
        if (err != ESP_OK) {
            abort(esp_err_to_name(err));
            return false;
        }
    }

    const size_t chunk = std::min(kEraseChunkBytes, erase_size_ - erase_offset_);
    const esp_err_t err = esp_partition_erase_range(partition_, erase_offset_, chunk);
    if (err != ESP_OK) {
        abort(esp_err_to_name(err));
        return false;
    }

    erase_idle_generation_ = idle0_generation.load(std::memory_order_relaxed);
    erase_offset_ += chunk;
    return erase_offset_ == erase_size_;
}

bool FirmwareInstaller::begin_write(const String &filename,
                                    size_t image_size,
                                    OtaUploadEncoding encoding,
                                    size_t wire_size,
                                    FirmwareInstallSource source,
                                    uint32_t *upload_id) {
    if (wire_size == 0) wire_size = image_size;

    if (!lock()) return false;
    if (upload_id && *upload_id && *upload_id != status_.upload_id) {
        unlock();
        return false;
    }

    if (!status_.prepared || status_.source != source ||
        prepared_image_size_ != image_size ||
        prepared_encoding_ != encoding ||
        prepared_wire_size_ != wire_size) {
        set_error_locked("ota_prepare_required");
        unlock();
        return false;
    }

    if (upload_id) *upload_id = status_.upload_id;
    status_.prepared = false;
    status_.writing = true;
    status_.ready = false;
    status_.encoding = encoding;
    status_.bytes = 0;
    status_.total_size = image_size;
    status_.wire_bytes = 0;
    status_.wire_total_size = wire_size;
    status_.progress_percent = 0;
    status_.last_error = "";
    prepared_at_ms_ = 0;
    write_last_activity_ms_ = millis();
    write_encoding_ = encoding;
    probe_size_ = 0;
    memset(probe_bytes_, 0, sizeof(probe_bytes_));
    image_magic_checked_ = false;

    write_buffer_ = static_cast<uint8_t *>(Memory::alloc_dma(kWriteChunkBytes));
    if (!write_buffer_) {
        abort("ota_write_buffer_alloc_failed");
        unlock();
        return false;
    }

    // Preparation erased this same partition; resume at byte zero without
    // another erase in the HTTP callback or on subsequent small writes.
    esp_err_t err = esp_ota_resume(partition_, 0, 0, &ota_handle_);
    if (err != ESP_OK) {
        abort(esp_err_to_name(err));
        unlock();
        return false;
    }
    if (encoding == OtaUploadEncoding::Zlib && !begin_zlib_decoder()) {
        abort("zlib_alloc_failed");
        unlock();
        return false;
    }

    Log::logf(CAT_OTA, LOG_INFO,
              "ESP OTA start source=%s file=%s partition=%s image_size=%u "
              "encoding=%s wire_size=%u\n",
              firmware_install_source_name(source), filename.c_str(),
              partition_->label, static_cast<unsigned>(image_size),
              ota_upload_encoding_name(encoding),
              static_cast<unsigned>(wire_size));
    unlock();
    return true;
}

bool FirmwareInstaller::write(size_t index, const uint8_t *data, size_t len,
                              uint32_t upload_id) {
    if (!lock()) return false;
    if (upload_id && upload_id != status_.upload_id) {
        unlock();
        return false;
    }

    // Hold the recursive lock across dispatch so an expired writer cannot
    // touch its successor between the ID check and the flash write.
    bool ok;
    if (write_encoding_ == OtaUploadEncoding::Auto) {
        ok = write_auto(index, data, len);
    } else if (write_encoding_ == OtaUploadEncoding::Zlib) {
        ok = write_zlib(index, data, len);
    } else {
        ok = write_plain(index, data, len);
    }

    unlock();
    return ok;
}

bool FirmwareInstaller::write_auto(size_t index,
                                   const uint8_t *data,
                                   size_t len) {
    if (!lock()) return false;
    if (!status_.writing || !partition_ || !ota_handle_) {
        if (!status_.last_error.length()) {
            set_error_locked("upload_not_active");
        }
        unlock();
        return false;
    }
    if (index != probe_size_) {
        unlock();
        abort("upload_offset_mismatch");
        return false;
    }
    if (!data || len == 0) {
        write_last_activity_ms_ = millis();
        unlock();
        return true;
    }

    if (probe_size_ == 0 && len >= sizeof(probe_bytes_)) {
        uint8_t header[2] = {data[0], data[1]};
        unlock();
        if (!resolve_encoding(header)) return false;
        return write(index, data, len);
    }

    const size_t needed = sizeof(probe_bytes_) - probe_size_;
    const size_t copied = std::min(needed, len);
    memcpy(probe_bytes_ + probe_size_, data, copied);
    probe_size_ += copied;
    write_last_activity_ms_ = millis();
    const bool ready = probe_size_ == sizeof(probe_bytes_);
    uint8_t header[2] = {probe_bytes_[0], probe_bytes_[1]};
    unlock();

    if (!ready) return true;
    if (!resolve_encoding(header)) return false;
    if (!write(0, header, sizeof(header))) return false;
    if (len == copied) return true;
    return write(sizeof(header), data + copied, len - copied);
}

bool FirmwareInstaller::resolve_encoding(const uint8_t header[2]) {
    if (!header) return false;

    OtaUploadEncoding encoding = OtaUploadEncoding::Auto;
    if (header[0] == 0xE9) {
        encoding = OtaUploadEncoding::Plain;
    } else {
        const uint16_t zlib_header =
            static_cast<uint16_t>(header[0]) << 8 | header[1];
        const bool deflate = (header[0] & 0x0F) == 8;
        const bool window_valid = (header[0] >> 4) <= 7;
        const bool checksum_valid = zlib_header % 31 == 0;
        const bool preset_dictionary = (header[1] & 0x20) != 0;
        if (deflate && window_valid && checksum_valid && !preset_dictionary) {
            encoding = OtaUploadEncoding::Zlib;
        }
    }
    if (encoding == OtaUploadEncoding::Auto) {
        abort("unsupported_ota_image");
        return false;
    }

    if (!lock()) return false;
    if (!status_.writing || write_encoding_ != OtaUploadEncoding::Auto) {
        unlock();
        return false;
    }
    if (encoding == OtaUploadEncoding::Plain) {
        if (status_.total_size &&
            status_.total_size != status_.wire_total_size) {
            unlock();
            abort("upload_size_mismatch");
            return false;
        }
        if (status_.wire_total_size > partition_->size) {
            abort("image_too_large");
            unlock();
            return false;
        }
        status_.total_size = status_.wire_total_size;
    } else if (!begin_zlib_decoder()) {
        unlock();
        abort("zlib_alloc_failed");
        return false;
    }

    write_encoding_ = encoding;
    status_.encoding = encoding;
    unlock();
    return true;
}

bool FirmwareInstaller::write_plain(size_t index,
                                    const uint8_t *data,
                                    size_t len) {
    if (!lock()) return false;
    if (!status_.writing || !partition_ || !ota_handle_) {
        if (!status_.last_error.length()) {
            set_error_locked("upload_not_active");
        }
        unlock();
        return false;
    }
    if (!data || len == 0) {
        write_last_activity_ms_ = millis();
        unlock();
        return true;
    }

    if (index != status_.bytes) {
        Log::logf(CAT_OTA, LOG_ERROR,
                  "ESP OTA offset mismatch index=%u expected=%u len=%u "
                  "total=%u\n",
                  static_cast<unsigned>(index),
                  static_cast<unsigned>(status_.bytes),
                  static_cast<unsigned>(len),
                  static_cast<unsigned>(status_.total_size));
        abort("upload_offset_mismatch");
        unlock();
        return false;
    }
    if (status_.total_size == 0 || index > status_.total_size ||
        len > status_.total_size - index) {
        Log::logf(CAT_OTA, LOG_ERROR,
                  "ESP OTA overrun index=%u len=%u total=%u\n",
                  static_cast<unsigned>(index), static_cast<unsigned>(len),
                  static_cast<unsigned>(status_.total_size));
        abort("upload_overrun");
        unlock();
        return false;
    }
    if (index == 0 && data[0] != 0xE9) {
        abort("bad_esp32_image");
        unlock();
        return false;
    }

    write_last_activity_ms_ = millis();

    size_t offset = 0;
    while (offset < len) {
        const size_t chunk = std::min(kWriteChunkBytes, len - offset);
        if (!write_flash_chunk(data + offset, chunk) ||
            !apply_wire_progress(chunk)) {
            unlock();
            return false;
        }
        offset += chunk;
        yield();
    }

    write_last_activity_ms_ = millis();
    unlock();
    return true;
}

bool FirmwareInstaller::write_zlib(size_t index,
                                   const uint8_t *data,
                                   size_t len) {
    if (!lock()) return false;
    if (!status_.writing || !partition_ || !ota_handle_ || !zlib_decoder_ ||
        !zlib_dict_) {
        if (!status_.last_error.length()) {
            set_error_locked("upload_not_active");
        }
        unlock();
        return false;
    }
    if (!data || len == 0) {
        write_last_activity_ms_ = millis();
        unlock();
        return true;
    }

    if (index != status_.wire_bytes) {
        Log::logf(CAT_OTA, LOG_ERROR,
                  "ESP OTA zlib offset mismatch index=%u expected=%u "
                  "len=%u total=%u\n",
                  static_cast<unsigned>(index),
                  static_cast<unsigned>(status_.wire_bytes),
                  static_cast<unsigned>(len),
                  static_cast<unsigned>(status_.wire_total_size));
        abort("upload_offset_mismatch");
        unlock();
        return false;
    }
    if (status_.wire_total_size == 0 || index > status_.wire_total_size ||
        len > status_.wire_total_size - index) {
        Log::logf(CAT_OTA, LOG_ERROR,
                  "ESP OTA zlib overrun index=%u len=%u total=%u\n",
                  static_cast<unsigned>(index), static_cast<unsigned>(len),
                  static_cast<unsigned>(status_.wire_total_size));
        abort("upload_overrun");
        unlock();
        return false;
    }
    if (zlib_finished_) {
        abort("zlib_trailing_data");
        unlock();
        return false;
    }

    tinfl_decompressor *decoder =
        static_cast<tinfl_decompressor *>(zlib_decoder_);
    uint8_t *dict = zlib_dict_;
    const size_t wire_total_size = status_.wire_total_size;
    write_last_activity_ms_ = millis();

    const uint8_t *input = data;
    size_t remaining = len;
    bool drain_decoder = true;
    bool done = false;
    const char *decode_error = nullptr;

    while (remaining > 0 || drain_decoder) {
        drain_decoder = false;

        const size_t before_remaining = remaining;
        size_t in_size = remaining;
        const size_t out_pos =
            zlib_output_offset_ & (TINFL_LZ_DICT_SIZE - 1);
        size_t out_size = TINFL_LZ_DICT_SIZE - out_pos;

        uint32_t flags = TINFL_FLAG_PARSE_ZLIB_HEADER |
                         TINFL_FLAG_COMPUTE_ADLER32;
        if (index + (len - remaining) + in_size < wire_total_size) {
            flags |= TINFL_FLAG_HAS_MORE_INPUT;
        }

        const tinfl_status result = tinfl_decompress(
            decoder, input, &in_size, dict, dict + out_pos, &out_size, flags);

        if (out_size > 0 &&
            !write_decompressed_bytes(dict + out_pos, out_size)) {
            unlock();
            return false;
        }

        input += in_size;
        remaining -= in_size;
        zlib_output_offset_ += out_size;

        if (result == TINFL_STATUS_DONE) {
            done = true;
            if (remaining != 0) decode_error = "zlib_trailing_data";
            break;
        }
        if (result == TINFL_STATUS_NEEDS_MORE_INPUT) {
            if (remaining == 0) break;
        } else if (result == TINFL_STATUS_HAS_MORE_OUTPUT) {
            drain_decoder = true;
        } else {
            decode_error = result == TINFL_STATUS_ADLER32_MISMATCH
                               ? "zlib_checksum_failed"
                               : "zlib_decode_failed";
            Log::logf(CAT_OTA, LOG_ERROR,
                      "ESP OTA zlib failed status=%d in=%u/%u out=%u "
                      "total_out=%u\n",
                      static_cast<int>(result),
                      static_cast<unsigned>(len - remaining),
                      static_cast<unsigned>(len),
                      static_cast<unsigned>(out_size),
                      static_cast<unsigned>(zlib_output_offset_));
            break;
        }

        if (in_size == 0 && out_size == 0 &&
            before_remaining == remaining) {
            decode_error = "zlib_decode_stalled";
            break;
        }

        yield();
    }

    if (done) zlib_finished_ = true;
    write_last_activity_ms_ = millis();

    if (decode_error) {
        abort(decode_error);
        unlock();
        return false;
    }
    if (remaining != 0) {
        abort("zlib_decode_incomplete");
        unlock();
        return false;
    }

    const bool complete = apply_wire_progress(len);
    unlock();
    return complete;
}

bool FirmwareInstaller::finish(uint32_t upload_id) {
    if (!lock()) return false;
    if (upload_id && upload_id != status_.upload_id) {
        unlock();
        return false;
    }

    if (!status_.writing || !partition_ || !ota_handle_) {
        if (!status_.last_error.length()) {
            set_error_locked("upload_not_active");
        }
        unlock();
        return false;
    }
    if (write_encoding_ == OtaUploadEncoding::Auto) {
        abort("image_format_not_detected");
        unlock();
        return false;
    }

    if (write_encoding_ == OtaUploadEncoding::Zlib && !finish_zlib()) {
        unlock();
        return false;
    }
    if (status_.bytes == 0 ||
        (status_.total_size && status_.bytes != status_.total_size)) {
        abort("incomplete_upload");
        unlock();
        return false;
    }
    if (!status_.total_size) status_.total_size = status_.bytes;

    esp_err_t err = esp_ota_end(ota_handle_);
    if (err == ESP_OK) err = esp_ota_set_boot_partition(partition_);
    if (err != ESP_OK) {
        abort(esp_err_to_name(err));
        unlock();
        return false;
    }

    status_.writing = false;
    status_.ready = true;
    status_.progress_percent = 100;
    status_.last_error = "";
    prepared_image_size_ = 0;
    prepared_wire_size_ = 0;
    erase_size_ = 0;
    erase_offset_ = 0;
    erase_idle_generation_ = 0;
    prepared_encoding_ = OtaUploadEncoding::Auto;
    prepared_at_ms_ = 0;
    prepare_started_ms_ = 0;
    write_last_activity_ms_ = 0;
    reset_zlib_decoder();
    Memory::free(write_buffer_);
    write_buffer_ = nullptr;

    Log::logf(CAT_OTA, LOG_INFO,
              "ESP OTA complete source=%s bytes=%u wire_bytes=%u "
              "encoding=%s partition=%s; rebooting\n",
              firmware_install_source_name(status_.source),
              static_cast<unsigned>(status_.bytes),
              static_cast<unsigned>(status_.wire_bytes),
              ota_upload_encoding_name(write_encoding_), partition_->label);

    write_encoding_ = OtaUploadEncoding::Auto;
    ota_handle_ = 0;
    partition_ = nullptr;
    const uint32_t delay_ms = status_.source == FirmwareInstallSource::HttpUpload
        ? kHttpResponseRebootTimeoutMs : 2000;
    schedule_reboot(delay_ms, force_install_);
    unlock();
    return true;
}

void FirmwareInstaller::abort(const char *reason, bool log_error) {
    if (!lock()) return;

    const FirmwareInstallSource source = status_.source;
    if (source == FirmwareInstallSource::PartitionTable &&
        (status_.ready || status_.source_reserved)) {
        // Neither the committed table nor a failed restore can be cancelled.
        unlock();
        return;
    }
    if (log_error) {
        const uint32_t idle_ms = status_.writing
            ? static_cast<uint32_t>(millis() - write_last_activity_ms_) : 0;

        Log::logf(CAT_OTA, LOG_ERROR,
                  "ESP OTA failed source=%s: %s bytes=%u/%u "
                  "wire_bytes=%u/%u idle_ms=%lu partition_size=%u\n",
                  firmware_install_source_name(source),
                  reason ? reason : "aborted",
                  static_cast<unsigned>(status_.bytes),
                  static_cast<unsigned>(status_.total_size),
                  static_cast<unsigned>(status_.wire_bytes),
                  static_cast<unsigned>(status_.wire_total_size),
                  static_cast<unsigned long>(idle_ms),
                  static_cast<unsigned>(status_.partition_size));
    }

    if (ota_handle_) esp_ota_abort(ota_handle_);
    if (source == FirmwareInstallSource::PartitionTable) {
        finish_partition_operation(reason ? reason : "aborted");
    }
    clear_install_state_locked();
    set_error_locked(reason ? reason : "aborted");

    unlock();
}

void FirmwareInstaller::http_response_closed() {
    if (!lock()) return;

    if (status_.source == FirmwareInstallSource::HttpUpload &&
        status_.ready && status_.reboot_pending) {
        schedule_reboot(0, force_install_);
    }

    unlock();
}

bool FirmwareInstaller::request_prepared_reboot(RebootPreparation prepare,
                                               void *context) {
    if (!prepare || !lock()) return false;

    if (source_blocked_locked()) {
        unlock();
        return false;
    }
    reboot_preparation_ = prepare;
    reboot_preparation_context_ = context;
    reboot_at_ms_ = millis() + 500;
    if (!reboot_at_ms_) reboot_at_ms_ = 1;
    reboot_wait_logged_ = false;
    status_.reboot_pending = true;
    unlock();
    return true;
}

bool FirmwareInstaller::schedule_reboot(uint32_t delay_ms, bool force) {
    if (!force && StorageUsb::suspended()) {
        Log::logf(CAT_OTA, LOG_WARN, "reboot rejected: SD is assigned to USB");
        return false;
    }
    if (!lock()) return false;
    // Never accelerate a pending format or reboot an unsafe partition table.
    if ((force && reboot_preparation_) ||
        (status_.source == FirmwareInstallSource::PartitionTable && (force || !status_.ready))) {
        unlock();
        return false;
    }
    force_reboot_ = force;
    reboot_at_ms_ = millis() + delay_ms;
    if (!reboot_at_ms_) reboot_at_ms_ = 1;
    reboot_wait_logged_ = false;
    status_.reboot_pending = true;
    unlock();
    return true;
}

bool FirmwareInstaller::active() const {
    if (!lock()) return false;
    const bool result = status_.source_reserved || status_.prepare_pending ||
                        status_.prepared || status_.writing || status_.ready ||
                        status_.reboot_pending;
    unlock();
    return result;
}

bool FirmwareInstaller::as11_quiesce_required() const {
    if (!lock()) return false;
    const bool required = status_.prepare_pending || status_.prepared ||
                          status_.writing || status_.ready ||
                          status_.reboot_pending ||
                          (status_.source == FirmwareInstallSource::PartitionTable &&
                           status_.source_reserved);
    unlock();
    return required;
}

bool FirmwareInstaller::reboot_pending() const {
    if (!lock()) return false;
    const bool pending = status_.reboot_pending;
    unlock();
    return pending;
}

FirmwareInstallStatus FirmwareInstaller::status() const {
    if (!lock()) return FirmwareInstallStatus();
    const FirmwareInstallStatus copy = status_;
    unlock();
    return copy;
}

bool FirmwareInstaller::begin_zlib_decoder() {
    reset_zlib_decoder();

    zlib_decoder_ = Memory::calloc_large(1, sizeof(tinfl_decompressor), false);
    zlib_dict_ =
        static_cast<uint8_t *>(Memory::alloc_large(TINFL_LZ_DICT_SIZE, false));
    if (!zlib_decoder_ || !zlib_dict_) {
        reset_zlib_decoder();
        return false;
    }

    tinfl_init(static_cast<tinfl_decompressor *>(zlib_decoder_));
    zlib_output_offset_ = 0;
    zlib_finished_ = false;
    return true;
}

void FirmwareInstaller::reset_zlib_decoder() {
    if (zlib_decoder_) Memory::free(zlib_decoder_);
    if (zlib_dict_) Memory::free(zlib_dict_);

    zlib_decoder_ = nullptr;
    zlib_dict_ = nullptr;
    zlib_output_offset_ = 0;
    zlib_finished_ = false;
}

bool FirmwareInstaller::finish_zlib() {
    if (!lock()) return false;
    if (status_.wire_bytes != status_.wire_total_size) {
        abort("incomplete_wire_upload");
        unlock();
        return false;
    }
    if (!zlib_finished_) {
        abort("zlib_stream_incomplete");
        unlock();
        return false;
    }
    unlock();
    return true;
}

bool FirmwareInstaller::write_decompressed_bytes(const uint8_t *data,
                                                 size_t len) {
    if (!data || len == 0) return true;

    if (!image_magic_checked_) {
        if (data[0] != 0xE9) {
            abort("bad_esp32_image");
            return false;
        }
        image_magic_checked_ = true;
    }

    size_t offset = 0;
    while (offset < len) {
        const size_t chunk = std::min(kWriteChunkBytes, len - offset);
        if (!write_flash_chunk(data + offset, chunk)) return false;
        offset += chunk;
        yield();
    }

    return true;
}

bool FirmwareInstaller::write_flash_chunk(const uint8_t *data, size_t len) {
    const size_t limit = status_.total_size ? status_.total_size : partition_->size;
    if (status_.bytes > limit || len > limit - status_.bytes) {
        abort(status_.total_size ? "upload_overrun" : "decoded_image_too_large");
        return false;
    }

    // IDF writes PSRAM input through a 32-byte bounce buffer. Keep one
    // internal buffer for this upload so flash writes retain their chunk size.
    memcpy(write_buffer_, data, len);
    const esp_err_t err = esp_ota_write(ota_handle_, write_buffer_, len);
    if (err != ESP_OK) {
        abort(esp_err_to_name(err));
        return false;
    }

    status_.bytes += len;
    write_last_activity_ms_ = millis();
    if (status_.total_size) {
        status_.progress_percent = static_cast<uint8_t>(
            (status_.bytes * 100ULL) / status_.total_size);
    }
    if (status_.progress_percent != last_progress_log_percent_ &&
        (status_.progress_percent % 10 == 0 ||
         status_.progress_percent == 100)) {
        last_progress_log_percent_ = status_.progress_percent;
        Log::logf(CAT_OTA, LOG_DEBUG, "ESP OTA %u%%\n",
                  static_cast<unsigned>(status_.progress_percent));
    }
    return true;
}

bool FirmwareInstaller::apply_wire_progress(size_t bytes) {
    if (!lock()) return false;
    if (!status_.writing || status_.wire_total_size == 0 ||
        status_.wire_bytes > status_.wire_total_size ||
        bytes > status_.wire_total_size - status_.wire_bytes) {
        if (!status_.last_error.length()) {
            set_error_locked(status_.writing ? "upload_overrun"
                                             : "upload_not_active");
        }
        unlock();
        return false;
    }

    status_.wire_bytes += bytes;
    write_last_activity_ms_ = millis();
    if (!status_.total_size) {
        status_.progress_percent = static_cast<uint8_t>(
            (status_.wire_bytes * 100ULL) / status_.wire_total_size);
    }
    unlock();
    return true;
}

const char *FirmwareInstaller::source_blocked_locked(bool force) const {
    if (!force && StorageUsb::suspended()) return "usb_storage_active";
    const bool busy = status_.source_reserved || status_.prepare_pending ||
                      status_.prepared || status_.writing || status_.ready ||
                      status_.reboot_pending;
    return busy ? "ota_busy" : nullptr;
}

void FirmwareInstaller::set_error_locked(const char *error) {
    status_.last_error = error ? error : "error";
}

void FirmwareInstaller::clear_install_state_locked() {
    LargeObject::destroy(partition_update_);
    partition_update_ = nullptr;

    reset_zlib_decoder();
    Memory::free(write_buffer_);
    write_buffer_ = nullptr;
    ota_handle_ = 0;
    partition_ = nullptr;
    prepared_image_size_ = 0;
    prepared_wire_size_ = 0;
    erase_size_ = 0;
    erase_offset_ = 0;
    erase_idle_generation_ = 0;
    prepared_encoding_ = OtaUploadEncoding::Auto;
    prepared_at_ms_ = 0;
    prepare_started_ms_ = 0;
    write_last_activity_ms_ = 0;
    write_encoding_ = OtaUploadEncoding::Auto;
    probe_size_ = 0;
    memset(probe_bytes_, 0, sizeof(probe_bytes_));
    image_magic_checked_ = false;
    // Keep the upload ID with its final result, including after an abort.
    status_.source = FirmwareInstallSource::None;
    force_install_ = false;
    status_.encoding = OtaUploadEncoding::Auto;
    status_.source_reserved = false;
    status_.prepare_pending = false;
    status_.prepared = false;
    status_.writing = false;
    status_.ready = false;
    status_.partition = "";
    status_.bytes = 0;
    status_.total_size = 0;
    status_.wire_bytes = 0;
    status_.wire_total_size = 0;
    status_.progress_percent = 0;
    last_progress_log_percent_ = 255;
}

bool FirmwareInstaller::lock(TickType_t timeout) const {
    return !mutex_ || xSemaphoreTakeRecursive(mutex_, timeout) == pdTRUE;
}

void FirmwareInstaller::unlock() const {
    if (mutex_) xSemaphoreGiveRecursive(mutex_);
}

}  // namespace aircannect
