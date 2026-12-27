#pragma once

#include <stdint.h>
#include <vector>

#include "large_allocator.h"

namespace aircannect {

// Offsets belong to one import or receipt batch. They survive growth and
// move with the file table. Only resolve a pointer for immediate use.
class StorageExportPaths {
public:
    struct Offset {
        uint32_t value = UINT32_MAX;
    };

    struct File {
        Offset path;
        Offset name;
    };

    const char *operator[](Offset offset) const {
        return offset.value == UINT32_MAX ? "" : text_.data() + offset.value;
    }

    Offset append(const char *text);
    Offset receipt(const char *path);
    File file(const char *path, const char *name);
    void set_name(File &file, const char *name);

private:
    std::vector<char, LargeAllocator<char>> text_;
    Offset last_receipt_;
};

}  // namespace aircannect
