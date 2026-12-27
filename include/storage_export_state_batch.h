#pragma once

#include <memory>
#include <stdint.h>
#include <vector>

#include "large_byte_buffer.h"
#include "storage_export_paths.h"
#include "storage_path.h"

namespace aircannect {

class StorageExportInventoryView;

class StorageExportStateBatch {
public:
    void clear();
    bool empty() const { return entries_.empty(); }

    // Copy transient paths, or borrow offsets from one import that
    // remains alive until the receipts are flushed or cleared.
    bool add(const char *state_path, const char *local_path,
             uint64_t size, uint64_t mtime);
    bool add(const char *state_path, const StorageExportPaths &paths,
             StorageExportPaths::Offset local_path, uint64_t size, uint64_t mtime);

    const char *first_state_path() const;
    std::shared_ptr<const LargeByteBuffer> build_file(
        const StorageExportInventoryView &inventory,
        const char *state_path, const char *header = "") const;
    void erase_state_path(const char *state_path);

private:
    struct Entry {
        StorageExportPaths::Offset state;
        StorageExportPaths::Offset local;
        uint64_t size;
        uint64_t mtime;
    };

    const char *local_path(const Entry &entry) const;
    bool store(const char *state_path, const char *path, uint64_t size, uint64_t mtime,
               const StorageExportPaths *source, StorageExportPaths::Offset offset);

    StorageExportPaths owned_;
    const StorageExportPaths *import_ = nullptr;
    std::vector<Entry, LargeAllocator<Entry>> entries_;
};

}  // namespace aircannect
