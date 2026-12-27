#include "storage_export_paths.h"

#include <new>
#include <string.h>

#include "storage_path.h"

namespace aircannect {

StorageExportPaths::Offset StorageExportPaths::append(const char *text) {
    const size_t size = strlen(text) + 1;
    if (size > UINT32_MAX - text_.size()) throw std::bad_alloc();

    const Offset offset{static_cast<uint32_t>(text_.size())};
    text_.insert(text_.end(), text, text + size);
    return offset;
}

StorageExportPaths::Offset StorageExportPaths::receipt(const char *path) {
    // Consecutive files from one day share the same logical receipt.
    if (text_.empty() || strcmp((*this)[last_receipt_], path)) last_receipt_ = append(path);
    return last_receipt_;
}

StorageExportPaths::File StorageExportPaths::file(const char *path, const char *name) {
    File result;
    result.path = append(path);
    set_name(result, name);
    return result;
}

void StorageExportPaths::set_name(File &file, const char *name) {
    const char *path = (*this)[file.path];
    const char *base = storage_basename_from_path(path);
    if (name && *name && strcmp(name, base)) {
        file.name = append(name);
    } else {
        file.name.value = file.path.value + static_cast<uint32_t>(base - path);
    }
}

}  // namespace aircannect
