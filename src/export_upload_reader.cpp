#include "export_upload_reader.h"

#include <Arduino.h>
#include <esp_rom_md5.h>
#include <string.h>

#include "hex_util.h"
#include "memory_manager.h"
#include "string_util.h"

namespace aircannect {
namespace {

static constexpr size_t HASH_BUFFER_BYTES = 4096;

}  // namespace

bool ExportUploadReader::open() {
    char error[AC_STORAGE_ERROR_MAX] = {};
    return reader_.open(operation_, error, sizeof(error));
}

bool ExportUploadReader::read(uint8_t *out, size_t length, size_t &read) {
    read = 0;
    if (!out) return false;

    char error[AC_STORAGE_ERROR_MAX] = {};
    if (!reader_.read_exact(out, length, operation_, error, sizeof(error))) {
        return false;
    }
    read = length;
    return true;
}

bool ExportUploadReader::rewind() {
    char error[AC_STORAGE_ERROR_MAX] = {};
    return reader_.restart(operation_, error, sizeof(error));
}

bool ExportUploadReader::read_callback(void *ctx, uint8_t *out,
                                        size_t length, size_t &read) {
    auto *reader = static_cast<ExportUploadReader *>(ctx);
    return reader && reader->read(out, length, read);
}

bool ExportUploadReader::reset_callback(void *ctx) {
    auto *reader = static_cast<ExportUploadReader *>(ctx);
    return reader && reader->rewind();
}

bool ExportUploadReader::compute_content_hash(
    const char *name, char *out, size_t out_size,
    char *error_out, size_t error_out_size) {
    if (!out || out_size < 33 ||
        !reader_.open() || !name || !*name) {
        copy_cstr(error_out, error_out_size, "hash_not_ready");
        return false;
    }

    uint8_t *buffer = static_cast<uint8_t *>(
        Memory::alloc_large(HASH_BUFFER_BYTES, false));
    if (!buffer) {
        copy_cstr(error_out, error_out_size, "hash_buffer_alloc");
        return false;
    }

    md5_context_t md5;
    esp_rom_md5_init(&md5);
    uint64_t read_total = 0;
    bool ok = true;

    while (ok && read_total < reader_.size()) {
        const uint64_t remaining = reader_.size() - read_total;
        const size_t wanted = remaining > HASH_BUFFER_BYTES
            ? HASH_BUFFER_BYTES
            : static_cast<size_t>(remaining);
        if (!reader_.read_exact(buffer, wanted, operation_,
                                error_out, error_out_size)) {
            ok = false;
            break;
        }

        esp_rom_md5_update(&md5, buffer, wanted);
        read_total += wanted;
        taskYIELD();
    }
    Memory::free(buffer);
    if (!ok) {
        reader_.close(false);
        return false;
    }

    esp_rom_md5_update(&md5,
                       reinterpret_cast<const uint8_t *>(name),
                       strlen(name));
    uint8_t digest[16];
    esp_rom_md5_final(digest, &md5);
    (void)hex_encode(digest, sizeof(digest), out, out_size, HexCase::Lower);
    reader_.close(true);
    return true;
}

}  // namespace aircannect
