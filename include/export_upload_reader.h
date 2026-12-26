#pragma once

#include "storage_stream_reader.h"

namespace aircannect {

class ExportUploadReader {
public:
    ExportUploadReader(StorageStreamReader &reader,
                       const BackgroundOperationControl &operation)
        : reader_(reader), operation_(operation) {}

    bool open();
    bool read(uint8_t *out, size_t length, size_t &read);
    bool rewind();

    // Both import APIs accept MD5 over the transmitted range and its remote name.
    bool compute_content_hash(const char *name, char *out, size_t out_size,
                              char *error_out, size_t error_out_size);

    static bool read_callback(void *ctx, uint8_t *out, size_t length, size_t &read);
    static bool reset_callback(void *ctx);

private:
    StorageStreamReader &reader_;
    const BackgroundOperationControl &operation_;
};

}  // namespace aircannect
