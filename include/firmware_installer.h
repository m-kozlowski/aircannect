#pragma once

#include <Arduino.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdint.h>
#include <memory>

namespace aircannect {

enum class OtaUploadEncoding : uint8_t {
    Auto,
    Plain,
    Zlib,
};

enum class FirmwareInstallSource : uint8_t {
    None,
    HttpUpload,
    Url,
    PartitionTable,
};

const char *ota_upload_encoding_name(OtaUploadEncoding encoding);
bool parse_ota_upload_encoding(const char *value, OtaUploadEncoding &out);
const char *firmware_install_source_name(FirmwareInstallSource source);

struct FirmwareInstallStatus {
    uint32_t boot_id = 0;
    uint32_t upload_id = 0;
    FirmwareInstallSource source = FirmwareInstallSource::None;
    OtaUploadEncoding encoding = OtaUploadEncoding::Auto;
    bool source_reserved = false;
    bool prepare_pending = false;
    bool prepared = false;
    bool writing = false;
    bool ready = false;
    bool reboot_pending = false;
    bool expansion_pending = false;
    size_t bytes = 0;
    size_t total_size = 0;
    size_t wire_bytes = 0;
    size_t wire_total_size = 0;
    uint8_t progress_percent = 0;
    const char *running_partition = "";
    String partition;
    size_t partition_size = 0;
    String last_error;
};

class FlashPartitionUpdate;

enum class PartitionOperation : uint8_t {
    Inspect,
    CreateCoredump,
    Expand16MiB,
};

struct PartitionOperationResult {
    PartitionOperation operation = PartitionOperation::Inspect;
    bool created = false;
    bool bootloader_updated = false;
    String error;
    std::shared_ptr<const FlashPartitionUpdate> inspection;
};

class FirmwareInstaller {
public:
    using RebootPreparation = bool (*)(void *context);
    static constexpr uint32_t WriteIdleTimeoutSeconds = 60;

    void begin(uint32_t boot_id, bool migrate_xiao = false);
    void poll(bool reboot_allowed = true, bool therapy_active = false,
              bool migration_allowed = false);

    // Console requests share the same writer as automatic expansion.
    bool request_partition(PartitionOperation operation, bool &already_exists);
    bool take_partition_result(PartitionOperationResult &result);

    // Source admission
    bool reserve_source(FirmwareInstallSource source,
                        OtaUploadEncoding encoding = OtaUploadEncoding::Auto,
                        size_t image_size = 0,
                        size_t wire_size = 0, bool force = false);
    bool owned_by(FirmwareInstallSource source) const;

    // Prepared partition writer
    bool request_prepare(size_t image_size,
                         OtaUploadEncoding encoding,
                         size_t wire_size,
                         FirmwareInstallSource source, bool force = false);
    void poll_prepare(bool as11_quiesced, bool as11_quiesce_timed_out,
                      bool oximetry_suspended);
    // HTTP passes the expected ID (zero for older clients) and receives
    // the ID to use for all subsequent callbacks of this request.
    bool begin_write(const String &filename,
                     size_t image_size,
                     OtaUploadEncoding encoding,
                     size_t wire_size,
                     FirmwareInstallSource source,
                     uint32_t *upload_id = nullptr);
    bool write(size_t index, const uint8_t *data, size_t len,
               uint32_t upload_id = 0);
    bool finish(uint32_t upload_id = 0);
    void abort(const char *reason, bool log_error = true);

    // Lifecycle and query
    void http_response_closed();
    bool request_prepared_reboot(RebootPreparation prepare, void *context);
    bool schedule_reboot(uint32_t delay_ms = 750, bool force = false);
    bool active() const;
    bool as11_quiesce_required() const;
    bool reboot_pending() const;
    FirmwareInstallStatus status() const;

private:
    // Partition writer
    bool reserve_target_locked();
    uint32_t next_upload_id_locked();
    bool erase_partition_step();
    bool begin_zlib_decoder();
    void reset_zlib_decoder();
    void queue_partition_locked(PartitionOperation operation, bool automatic);
    void poll_partition_update();
    void finish_partition_operation(const char *error, bool created = false);
    bool write_auto(size_t index, const uint8_t *data, size_t len);
    bool resolve_encoding(const uint8_t header[2]);
    bool write_plain(size_t index, const uint8_t *data, size_t len);
    bool write_zlib(size_t index, const uint8_t *data, size_t len);
    bool finish_zlib();
    bool write_decompressed_bytes(const uint8_t *data, size_t len);
    bool write_flash_chunk(const uint8_t *data, size_t len);
    bool apply_wire_progress(size_t bytes);

    // Shared state
    const char *source_blocked_locked(bool force = false) const;
    void set_error_locked(const char *error);
    void clear_install_state_locked();
    bool lock(TickType_t timeout = portMAX_DELAY) const;
    void unlock() const;

    FirmwareInstallStatus status_;
    mutable SemaphoreHandle_t mutex_ = nullptr;

    uint32_t reboot_at_ms_ = 0;
    bool reboot_wait_logged_ = false;
    bool force_reboot_ = false;
    RebootPreparation reboot_preparation_ = nullptr;
    void *reboot_preparation_context_ = nullptr;
    uint32_t last_progress_log_percent_ = 255;

    uint32_t last_upload_id_ = 0;
    esp_ota_handle_t ota_handle_ = 0;
    uint8_t *write_buffer_ = nullptr;
    const esp_partition_t *partition_ = nullptr;
    size_t prepared_image_size_ = 0;
    size_t prepared_wire_size_ = 0;
    size_t erase_size_ = 0;
    size_t erase_offset_ = 0;
    uint32_t erase_idle_generation_ = 0;
    uint32_t prepared_at_ms_ = 0;
    uint32_t prepare_started_ms_ = 0;
    bool force_install_ = false;
    uint32_t write_last_activity_ms_ = 0;
    OtaUploadEncoding prepared_encoding_ = OtaUploadEncoding::Auto;
    OtaUploadEncoding write_encoding_ = OtaUploadEncoding::Auto;
    uint8_t probe_bytes_[2] = {};
    size_t probe_size_ = 0;
    void *zlib_decoder_ = nullptr;
    uint8_t *zlib_dict_ = nullptr;
    size_t zlib_output_offset_ = 0;
    bool zlib_finished_ = false;
    bool image_magic_checked_ = false;

    FlashPartitionUpdate *partition_update_ = nullptr;
    PartitionOperation partition_operation_ = PartitionOperation::Inspect;
    bool automatic_expansion_ = false;
    bool partition_result_ready_ = false;
    PartitionOperationResult partition_result_;
};

}  // namespace aircannect
