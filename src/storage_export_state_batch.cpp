#include "storage_export_state_batch.h"

#include <algorithm>
#include <stdio.h>
#include <string.h>

#include "storage_export_inventory.h"
#include "storage_export_plan.h"

namespace aircannect {
namespace {

bool format_state_line(char *out,
                       size_t out_size,
                       const char *path,
                       uint64_t size,
                       uint64_t mtime,
                       size_t &length_out) {
    const int written = snprintf(
        out,
        out_size,
        "%llu\t%llu\t%s\n",
        static_cast<unsigned long long>(size),
        static_cast<unsigned long long>(mtime),
        path ? path : "");
    if (written <= 0 || static_cast<size_t>(written) >= out_size) return false;

    length_out = static_cast<size_t>(written);
    return true;
}

bool entry_uses_state_path(const StorageExportInventoryEntryView &entry,
                           const char *state_dir,
                           const char *state_path) {
    char expected[AC_STORAGE_PATH_MAX] = {};
    return entry.path && entry.local_state_complete &&
           storage_export_build_state_path(state_dir,
                                           entry.path,
                                           expected,
                                           sizeof(expected)) &&
           strcmp(expected, state_path) == 0;
}

}  // namespace

void StorageExportStateBatch::clear() {
    *this = {};
}

const char *StorageExportStateBatch::local_path(const Entry &entry) const {
    return (import_ ? *import_ : owned_)[entry.local];
}

bool StorageExportStateBatch::add(const char *state_path, const char *path,
                                  uint64_t size, uint64_t mtime) {
    return store(state_path, path, size, mtime, nullptr, {});
}

bool StorageExportStateBatch::add(const char *state_path, const StorageExportPaths &paths,
                                  StorageExportPaths::Offset local, uint64_t size, uint64_t mtime) {
    return store(state_path, paths[local], size, mtime, &paths, local);
}

bool StorageExportStateBatch::store(const char *state_path, const char *path,
                                    uint64_t size, uint64_t mtime,
                                    const StorageExportPaths *source,
                                    StorageExportPaths::Offset offset) try {
    if (!state_path || !*state_path || !path || !*path) return false;
    if (!empty() && import_ != source) return false;

    for (auto &entry : entries_) {
        if (strcmp(owned_[entry.state], state_path) || strcmp(local_path(entry), path)) continue;

        entry.size = size;
        entry.mtime = mtime;
        return true;
    }

    import_ = source;
    const auto state = owned_.receipt(state_path);
    if (!source) offset = owned_.append(path);
    entries_.push_back({state, offset, size, mtime});
    return true;
} catch (const std::bad_alloc &) {
    return false;
}

const char *StorageExportStateBatch::first_state_path() const {
    return empty() ? nullptr : owned_[entries_.front().state];
}

std::shared_ptr<const LargeByteBuffer> StorageExportStateBatch::build_file(
    const StorageExportInventoryView &inventory,
    const char *state_path, const char *header) const {
    if (!state_path || !*state_path) return {};

    const size_t header_size = strlen(header);
    const auto render = [&](LargeByteBuffer *out, size_t &offset) {
        offset = header_size;
        if (out) memcpy(out->data(), header, header_size);

        const auto append = [&](const char *path, uint64_t size, uint64_t mtime) {
            char line[AC_STORAGE_PATH_MAX + 64];
            size_t length;
            if (!format_state_line(line, sizeof(line), path, size, mtime, length) ||
                length > (out ? out->size() : SIZE_MAX) - offset) return false;

            if (out) memcpy(out->data() + offset, line, length);
            offset += length;
            return true;
        };

        for (size_t i = 0; i < inventory.source_size(); ++i) {
            StorageExportInventoryEntryView entry;
            if (!inventory.entry(i, entry) ||
                !entry_uses_state_path(entry, inventory.state_dir(), state_path)) continue;

            if (!append(entry.path, entry.info.size, entry.info.mtime)) return false;
        }

        for (const auto &entry : entries_) {
            if (strcmp(owned_[entry.state], state_path)) continue;

            const char *path = local_path(entry);
            StorageExportInventoryEntryView existing;
            if (inventory.find_file(path, existing) && existing.local_state_complete &&
                existing.info.size == entry.size && existing.info.mtime == entry.mtime) continue;

            if (!append(path, entry.size, entry.mtime)) return false;
        }
        return true;
    };

    size_t total = 0;
    if (!render(nullptr, total) || !total) return {};

    auto bytes = LargeByteBuffer::allocate(total);
    size_t written = 0;
    if (!bytes || !render(bytes.get(), written) || written != total) return {};

    return LargeByteBuffer::freeze(std::move(bytes));
}

void StorageExportStateBatch::erase_state_path(const char *state_path) {
    if (!state_path) return;

    const auto matches = [&](const Entry &entry) {
        return !strcmp(owned_[entry.state], state_path);
    };
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), matches), entries_.end());
    if (empty()) clear();
}

}  // namespace aircannect
