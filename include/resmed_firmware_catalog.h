#pragma once

#include <memory>
#include <stddef.h>
#include <stdint.h>

#include "resmed_firmware_image.h"
#include "storage_bounded_file_loader.h"
#include "storage_scan_port.h"

namespace aircannect {

static constexpr const char *AC_RESMED_FIRMWARE_REPOSITORY_PATH =
    "/aircannect/resmed-firmware";
static constexpr const char *AC_RESMED_BOOTLOADER_REPOSITORY_PATH =
    "/aircannect/resmed-firmware/bootloaders";

static constexpr const char *AC_RESMED_OPENFGBL_PATH =
    "/aircannect/resmed-firmware/bootloaders/openfgbl.bin";

enum class ResmedFirmwareNameHint : uint8_t {
    Abc,
    Raw,
    Unsupported,
};

struct ResmedFirmwareEntryView {
    const char *path = nullptr;
    const char *filename = nullptr;
    ResmedFirmwareNameHint name_hint = ResmedFirmwareNameHint::Unsupported;
    uint64_t size = 0;
    uint64_t modified = 0;
};

const char *resmed_firmware_name_hint_name(ResmedFirmwareNameHint hint);
ResmedFirmwareNameHint resmed_firmware_name_hint_for_filename(
    const char *filename);

bool resmed_firmware_bootloader_path(
    const char *bootloader_version,
    ResmedBootloaderKind kind,
    char *directory_out,
    size_t directory_out_size,
    char *path_out,
    size_t path_out_size);
bool resmed_firmware_patched_bootloader_path(
    const char *bootloader_version,
    char *directory_out,
    size_t directory_out_size,
    char *path_out,
    size_t path_out_size);

// Frozen candidates for one explicit recovery confirmation.
class ResmedBootloaderChoices {
public:
    struct Image {
        char path[AC_STORAGE_PATH_MAX] = {};
        char version[16] = {};
        std::shared_ptr<const LargeByteBuffer> bytes;
    };

    void begin(StorageReadPort &port, const char *bid);
    bool poll();
    void clear();

    const Image &patched() const { return patched_; }
    const Image &openfgbl() const { return openfgbl_; }
    const char *error() const { return error_; }

private:
    StorageBoundedFileLoader loader_;
    ResmedBootloaderInspector inspector_;
    Image patched_, openfgbl_;
    char compatibility_version_[16] = {};
    char error_[AC_STORAGE_ERROR_MAX] = {};
    uint32_t generation_ = 0;
    ResmedBootloaderKind checking_ = ResmedBootloaderKind::Unknown;
};

class ResmedFirmwareCatalogSnapshot {
public:
    ~ResmedFirmwareCatalogSnapshot();

    static std::shared_ptr<const ResmedFirmwareCatalogSnapshot> build(
        const StorageScanSnapshot &scan,
        uint32_t revision);

    size_t size() const { return entry_count_; }
    uint32_t revision() const { return revision_; }
    bool truncated() const { return truncated_; }
    bool entry(size_t index, ResmedFirmwareEntryView &out) const;
    bool contains_file(const char *path) const;

private:
    static constexpr size_t MaxEntries = 512;

    struct Entry {
        uint64_t size = 0;
        uint64_t modified = 0;
        uint32_t path_offset = 0;
        uint32_t filename_offset = 0;
        ResmedFirmwareNameHint name_hint =
            ResmedFirmwareNameHint::Unsupported;
    };

    Entry *entries_ = nullptr;
    size_t entry_count_ = 0;
    char *paths_ = nullptr;
    size_t paths_length_ = 0;
    uint32_t revision_ = 0;
    bool truncated_ = false;
};

}  // namespace aircannect
