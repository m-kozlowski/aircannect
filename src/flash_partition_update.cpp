#include "flash_partition_update.h"
#include "memory_manager.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <esp_flash.h>
#include <esp_flash_encrypt.h>
#include <esp_flash_internal.h>
#include <esp_image_format.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_rom_md5.h>
#include <esp_secure_boot.h>
#include <mbedtls/sha256.h>

namespace aircannect {
namespace {

constexpr uint32_t DumpSize = 0x10000;
constexpr uint32_t LegacySize = 0x800000;
constexpr uint32_t ExpandedSize = 0x1000000;
constexpr uint32_t NewApp1 = ExpandedSize / 2;
constexpr uint32_t NewSlotSize = NewApp1 - 0x10000;
constexpr uint32_t NewDump = ExpandedSize - DumpSize;

// SHA-256 trailers of the XIAO Plus bootloader shipped in the 2.1.0-3.0.0
// initial images and the same image built for 16 MB by esptool.
constexpr size_t BootDigestOffset = 0x4df0;
constexpr size_t BootTailSector = 0x4000;
constexpr size_t BootCopySize = BootTailSector + ESP_PARTITION_TABLE_SIZE;
constexpr uint8_t LegacyDigest[32] = {
    0x05, 0xdc, 0x0b, 0x58, 0xdf, 0x98, 0x45, 0x87, 0xef, 0x63, 0x7a, 0x7c, 0x04, 0xde, 0xba, 0x97,
    0x46, 0xf5, 0x08, 0xff, 0x74, 0x7a, 0xf9, 0x0f, 0xbe, 0x05, 0x8e, 0xe7, 0x8a, 0x84, 0x9d, 0x3c,
};
constexpr uint8_t ExpandedDigest[32] = {
    0x9f, 0x87, 0x1b, 0x01, 0x1d, 0xb2, 0x66, 0x8a, 0x05, 0x59, 0x76, 0x43, 0x2e, 0x9d, 0x05, 0x7b,
    0xfe, 0x12, 0x98, 0x7c, 0x0e, 0x06, 0x59, 0x93, 0xc6, 0xb9, 0xdf, 0xe6, 0xd6, 0xee, 0x85, 0xcd,
};

bool erased(const unsigned char *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        if (bytes[i] != 0xff) return false;
    }
    return true;
}

}  // namespace

bool FlashPartitionUpdate::fail(const char *error) {
    error_ = error;
    return false;
}

bool FlashPartitionUpdate::prepare(bool expand) {
    prepared_ = false;
    update_bootloader_ = false;
    stage_ = Stage::Idle;
    exists_ = false;
    error_ = "";
    layout_ = {};

    if (esp_flash_encryption_enabled() || esp_secure_boot_enabled()) {
        return fail("secure_flash_unsupported");
    }
    if (ESP_PARTITION_TABLE_OFFSET != 0x8000) {
        return fail("partition_table_offset_unsupported");
    }

    uint32_t flash_size = 0;
    if (esp_flash_get_size(nullptr, &flash_size) != ESP_OK) {
        return fail("flash_size_unavailable");
    }
    // The flash driver may write its output while PSRAM is inaccessible.
    uint32_t physical_size = 0;
    if (esp_flash_get_physical_size(nullptr, &physical_size) != ESP_OK) {
        return fail("physical_flash_size_unavailable");
    }

    layout_.flash_size = flash_size;
    layout_.physical_size = physical_size;
    if (flash_size != LegacySize && flash_size != ExpandedSize) {
        return fail("flash_size_unsupported");
    }

    if (esp_flash_read(nullptr, original_, ESP_PARTITION_TABLE_OFFSET,
                       sizeof(original_)) != ESP_OK) {
        return fail("partition_table_read_failed");
    }

    const auto *entries =
        reinterpret_cast<const esp_partition_info_t *>(original_);
    int count = 0;
    if (esp_partition_table_verify(entries, false, &count) != ESP_OK) {
        return fail("partition_table_invalid");
    }
    layout_.entry_count = count;

    // The 8 MiB table is also used on boards with 16 MiB flash. Select the
    // candidate from app1's offset, then verify every entry against it below.
    const uint32_t layout_size = count >= 4 && entries[3].pos.offset == 0x400000
        ? LegacySize : ExpandedSize;
    const uint32_t slot_size = layout_size / 2 - 0x10000;
    layout_.layout_size = layout_size;
    dump_offset_ = layout_size - DumpSize;
    const esp_partition_info_t expected[] = {
        {ESP_PARTITION_MAGIC, 1, 2, {0x9000, 0x5000}, "nvs", 0},
        {ESP_PARTITION_MAGIC, 1, 0, {0xe000, 0x2000}, "otadata", 0},
        {ESP_PARTITION_MAGIC, 0, 0x10,
         {0x10000, slot_size}, "app0", 0},
        {ESP_PARTITION_MAGIC, 0, 0x11,
         {layout_size / 2, slot_size}, "app1", 0},
        {ESP_PARTITION_MAGIC, ESP_PARTITION_TYPE_DATA,
         ESP_PARTITION_SUBTYPE_DATA_COREDUMP,
         {dump_offset_, DumpSize}, "coredump", 0},
    };

    // Accept only the historical AirCANnect tables, with an MD5 terminator.
    const bool entries_match = layout_size <= flash_size &&
        (count == 4 || count == 5) &&
        memcmp(entries, expected, count * sizeof(*entries)) == 0;
    const bool md5_present = entries[count].magic == ESP_PARTITION_MAGIC_MD5;
    const size_t end = (count + 1) * sizeof(*entries);
    const bool tail_erased = erased(original_ + end, sizeof(original_) - end);

    layout_.entries_match = entries_match;
    layout_.md5_present = md5_present;
    layout_.tail_erased = tail_erased;
    if (!tail_erased) {
        size_t offset = end;
        while (original_[offset] == 0xff) ++offset;
        layout_.extra_address = ESP_PARTITION_TABLE_OFFSET + offset;
        layout_.extra_byte = original_[offset];
    }

    if (!entries_match || !md5_present || !tail_erased) {
        return fail("partition_layout_unsupported");
    }

    exists_ = count == 5;
    if (expand ? layout_size == ExpandedSize : exists_) return true;

    for (uint32_t offset = 0; !exists_ && offset < DumpSize; offset += sizeof(scratch_)) {
        if (esp_flash_read(nullptr, scratch_, dump_offset_ + offset,
                           sizeof(scratch_)) != ESP_OK) {
            return fail("coredump_area_read_failed");
        }
        if (!erased(scratch_, sizeof(scratch_))) {
            return fail("coredump_area_not_empty");
        }
    }

    memcpy(replacement_, original_, sizeof(original_));
    memcpy(replacement_ + 4 * sizeof(*entries), &expected[4], sizeof(*entries));

    if (expand) {
        if (!prepare_expansion()) return false;
        if (update_bootloader_) {
            // The new bootloader must start with the old table before we
            // can access the upper half or publish a larger table.
            prepared_ = true;
            return true;
        }

        auto *next = reinterpret_cast<esp_partition_info_t *>(replacement_);
        next[2].pos.size = NewSlotSize;
        next[3].pos = {NewApp1, NewSlotSize};
        next[4].pos.offset = NewDump;
    }

    auto *md5 = replacement_ + 5 * sizeof(*entries);
    memset(md5, 0xff, sizeof(*entries));
    const uint16_t magic = ESP_PARTITION_MAGIC_MD5;
    memcpy(md5, &magic, sizeof(magic));

    md5_context_t context;
    esp_rom_md5_init(&context);
    esp_rom_md5_update(&context, replacement_, 5 * sizeof(*entries));
    esp_rom_md5_final(md5 + ESP_PARTITION_MD5_OFFSET, &context);

    const auto *replacement = reinterpret_cast<const esp_partition_info_t *>(replacement_);
    int replacement_count = 0;
    if (esp_partition_table_verify(replacement, false, &replacement_count) != ESP_OK ||
        replacement_count != 5) {
        return fail("partition_replacement_invalid");
    }

    prepared_ = !expand;
    return true;
}

bool FlashPartitionUpdate::check_source(const esp_partition_pos_t &position) {
    esp_image_metadata_t image = {};
    if (esp_image_verify(ESP_IMAGE_VERIFY, &position, &image) != ESP_OK ||
        !image.image.hash_appended || !image.image_len || image.image_len > position.size) {
        return fail("partition_image_invalid");
    }

    image_offset_ = position.offset;
    image_size_ = image.image_len;
    return true;
}

bool FlashPartitionUpdate::prepare_expansion() {
    if (layout_.physical_size != ExpandedSize) return fail("flash_16mb_required");

    const esp_partition_pos_t bootloader = {0, ESP_PARTITION_TABLE_OFFSET};
    esp_image_metadata_t boot = {};
    update_bootloader_ = layout_.flash_size == LegacySize;
    const auto expected = update_bootloader_ ? ESP_IMAGE_FLASH_SIZE_8MB : ESP_IMAGE_FLASH_SIZE_16MB;
    if (esp_image_verify(ESP_IMAGE_VERIFY, &bootloader, &boot) != ESP_OK) {
        return fail(update_bootloader_ ? "bootloader_8mb_unknown" : "bootloader_16mb_required");
    }
    if (boot.image.spi_size != expected) {
        return fail("bootloader_16mb_required");
    }
    if (update_bootloader_ &&
        (!boot.image.hash_appended || boot.image_len != BootDigestOffset + sizeof(LegacyDigest))) {
        return fail("bootloader_8mb_unknown");
    }

    // The OTA selector stores a slot number. Keep app0 in place and stage
    // a bootable app1 at its new offset without modifying otadata or NVS.
    const auto *running = esp_ota_get_running_partition();
    const auto *selected = esp_ota_get_boot_partition();
    if (!running || !selected || running->address != selected->address ||
        (running->address != entry(2).pos.offset && running->address != entry(3).pos.offset)) {
        return fail("partition_boot_slot_mismatch");
    }

    esp_ota_img_states_t state;
    const esp_err_t result = esp_ota_get_state_partition(running, &state);
    const bool initial = result == ESP_ERR_NOT_FOUND && running->address == entry(2).pos.offset;
    if (!initial && (result != ESP_OK ||
                     (state != ESP_OTA_IMG_VALID && state != ESP_OTA_IMG_UNDEFINED))) {
        return fail("partition_boot_not_confirmed");
    }

    if (!check_source(entry(2).pos)) return false;
    if (running->address == entry(3).pos.offset && !check_source(entry(3).pos)) return false;
    if (update_bootloader_) return true;

    destination_ = NewApp1;
    stage_ = Stage::Check;
    return true;
}

bool FlashPartitionUpdate::stage_sector(uint8_t *buffer) {
    if (stage_ == Stage::Idle || !buffer) return fail("partition_staging_not_ready");
    if (stage_ == Stage::Verify) {
        const auto *next = reinterpret_cast<const esp_partition_info_t *>(replacement_);
        esp_image_metadata_t image = {};
        if (esp_image_verify(ESP_IMAGE_VERIFY, &next[3].pos, &image) != ESP_OK ||
            image.image_len != image_size_) {
            return fail("partition_copy_invalid");
        }

        stage_ = Stage::Idle;
        prepared_ = true;
        return true;
    }

    // Reject foreign data anywhere in the upper half before the first write.
    // A previous interrupted copy can be resumed from matching sectors.
    constexpr uint32_t sector = sizeof(scratch_);
    const uint32_t offset = destination_ - NewApp1;
    const bool app = offset < image_size_;
    const bool dump = exists_ && destination_ >= NewDump;
    if (esp_flash_read(nullptr, scratch_, destination_, sector) != ESP_OK) {
        return fail("partition_destination_read_failed");
    }

    const bool blank = erased(scratch_, sector);
    if ((app || dump) && (!blank || stage_ == Stage::Copy)) {
        const uint32_t source = app ? image_offset_ + offset
                                    : dump_offset_ + (destination_ - NewDump);
        const uint32_t bytes = app ? std::min(sector, image_size_ - offset) : sector;
        if (esp_flash_read(nullptr, buffer, source, bytes) != ESP_OK) {
            return fail("partition_source_read_failed");
        }
        memset(buffer + bytes, 0xff, sector - bytes);

        if (blank && !erased(buffer, sector)) {
            if (esp_flash_write(nullptr, buffer, destination_, sector) != ESP_OK ||
                esp_flash_read(nullptr, scratch_, destination_, sector) != ESP_OK ||
                memcmp(scratch_, buffer, sector) != 0) {
                return fail("partition_copy_failed");
            }
        } else if (memcmp(scratch_, buffer, sector) != 0) {
            return fail("partition_destination_not_empty");
        }
    } else if (!blank) {
        return fail("partition_destination_not_empty");
    }

    destination_ += sector;
    if (stage_ == Stage::Copy && destination_ >= NewApp1 + image_size_ &&
        destination_ < NewDump) {
        destination_ = exists_ ? NewDump : ExpandedSize;
    }
    if (destination_ == ExpandedSize) {
        destination_ = NewApp1;
        stage_ = stage_ == Stage::Check ? Stage::Copy : Stage::Verify;
    }
    return true;
}

bool FlashPartitionUpdate::prepare_bootloader(uint8_t *image) {
    if (esp_flash_read(nullptr, image, 0, BootCopySize) != ESP_OK) {
        return fail("bootloader_read_failed");
    }

    // IDF skips the appended SHA for an unsigned bootloader. Require the
    // exact published input and output before unlocking either sector.
    uint8_t digest[32];
    if (mbedtls_sha256(image, BootDigestOffset, digest, 0) != 0 ||
        memcmp(digest, LegacyDigest, sizeof(digest)) != 0 ||
        memcmp(image + BootDigestOffset, LegacyDigest, sizeof(digest)) != 0) {
        return fail("bootloader_8mb_unknown");
    }

    image[3] = 0x4f;
    if (mbedtls_sha256(image, BootDigestOffset, digest, 0) != 0 ||
        memcmp(digest, ExpandedDigest, sizeof(digest)) != 0) {
        return fail("bootloader_target_invalid");
    }
    memcpy(image + BootDigestOffset, digest, sizeof(digest));
    return true;
}

bool FlashPartitionUpdate::write_sector(uint32_t offset, const void *bytes, uint8_t *sector) {
    // Both transfers use preallocated internal RAM. In particular, reading
    // back to PSRAM could require an SDK allocation after the erase.
    memcpy(sector, bytes, sizeof(scratch_));
    return esp_flash_erase_region(nullptr, offset, sizeof(scratch_)) == ESP_OK &&
           esp_flash_write(nullptr, sector, offset, sizeof(scratch_)) == ESP_OK &&
           esp_flash_read(nullptr, sector, offset, sizeof(scratch_)) == ESP_OK &&
           memcmp(sector, bytes, sizeof(scratch_)) == 0;
}

bool FlashPartitionUpdate::write_bootloader(uint8_t *image, uint8_t *sector) {
    // Keep the original header until the tail has been read back. Preserve
    // the bytes after the image and never erase the three unchanged sectors.
    const bool tail_written = write_sector(BootTailSector, image + BootTailSector, sector);
    if (tail_written && write_sector(0, image, sector)) return true;

    image[3] = 0x3f;
    memcpy(image + BootDigestOffset, LegacyDigest, sizeof(LegacyDigest));
    const bool header_ok = !tail_written || write_sector(0, image, sector);
    const bool tail_ok = write_sector(BootTailSector, image + BootTailSector, sector);
    safe_to_reboot_ = header_ok && tail_ok;
    return false;
}

bool FlashPartitionUpdate::apply(uint8_t *sector) {
    if (!prepared_ || !sector) return fail("partition_update_not_prepared");
    prepared_ = false;

    if (esp_flash_read(nullptr, scratch_, ESP_PARTITION_TABLE_OFFSET,
                       sizeof(scratch_)) != ESP_OK ||
        memcmp(scratch_, original_, sizeof(original_)) != 0) {
        return fail("partition_table_changed");
    }

    std::unique_ptr<uint8_t, decltype(&Memory::free)> boot(nullptr, Memory::free);
    if (update_bootloader_) {
        boot.reset(static_cast<uint8_t *>(Memory::alloc_large(BootCopySize, false)));
        if (!boot) return fail("no_memory");
        if (!prepare_bootloader(boot.get())) return false;
    }

    if (esp_flash_set_dangerous_write_protection(
            esp_flash_default_chip, false) != ESP_OK) {
        return fail("partition_table_unlock_failed");
    }

    const bool written = boot ? write_bootloader(boot.get(), sector)
                              : write_sector(ESP_PARTITION_TABLE_OFFSET, replacement_, sector);
    if (!boot && !written) {
        safe_to_reboot_ = write_sector(ESP_PARTITION_TABLE_OFFSET, original_, sector);
    }
    const esp_err_t protection = esp_flash_set_dangerous_write_protection(
        esp_flash_default_chip, true);

    if (!safe_to_reboot_) return fail(boot ? "bootloader_restore_failed_no_reboot"
                                          : "partition_table_restore_failed_no_reboot");
    if (protection != ESP_OK) return fail("partition_table_protection_failed");
    if (!written) return fail(boot ? "bootloader_write_failed_restored"
                                   : "partition_table_write_failed_restored");
    return true;
}

}  // namespace aircannect
