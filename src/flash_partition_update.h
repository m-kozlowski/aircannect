#pragma once

#include <esp_flash_partitions.h>

namespace aircannect {

// Owned by FirmwareInstaller; only used after its normal OTA preparation.
class FlashPartitionUpdate {
public:
    struct Layout {
        uint32_t flash_size = 0;
        uint32_t physical_size = 0;
        uint32_t layout_size = 0;
        int entry_count = 0;
        bool entries_match = false;
        bool md5_present = false;
        bool tail_erased = false;
        uint32_t extra_address = 0;
        uint8_t extra_byte = 0;
    };

    bool prepare(bool expand = false);
    bool updating_bootloader() const { return update_bootloader_; }
    bool change_required() const { return staging() || prepared_; }
    bool staging() const { return stage_ != Stage::Idle; }
    bool stage_sector(uint8_t *buffer);
    bool apply(uint8_t *sector);

    bool exists() const { return exists_; }
    bool safe_to_reboot() const { return safe_to_reboot_; }
    const char *error() const { return error_; }
    const Layout &layout() const { return layout_; }
    const esp_partition_info_t &entry(size_t index) const {
        return reinterpret_cast<const esp_partition_info_t *>(original_)[index];
    }

private:
    enum class Stage : uint8_t { Idle, Check, Copy, Verify };

    bool fail(const char *error);
    bool prepare_expansion();
    bool check_source(const esp_partition_pos_t &position);
    bool prepare_bootloader(uint8_t *image);
    bool write_bootloader(uint8_t *image, uint8_t *sector);
    bool write_sector(uint32_t offset, const void *bytes, uint8_t *sector);

    alignas(4) unsigned char original_[ESP_PARTITION_TABLE_SIZE];
    alignas(4) unsigned char replacement_[ESP_PARTITION_TABLE_SIZE];
    alignas(4) unsigned char scratch_[ESP_PARTITION_TABLE_SIZE];
    uint32_t dump_offset_ = 0;
    uint32_t image_offset_ = 0;
    uint32_t image_size_ = 0;
    uint32_t destination_ = 0;
    Stage stage_ = Stage::Idle;
    bool prepared_ = false;
    bool update_bootloader_ = false;
    bool exists_ = false;
    bool safe_to_reboot_ = true;
    const char *error_ = "";
    Layout layout_;
};

}  // namespace aircannect
