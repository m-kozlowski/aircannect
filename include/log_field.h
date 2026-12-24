#pragma once

#include <debug_log.h>
#include <string_view>

namespace Log {

// Leave space for the category, severity and field name in a 192-byte record.
inline size_t chunk_bytes(std::string_view text) {
    constexpr size_t limit = 120;
    if (text.size() <= limit) return text.size();

    size_t count = limit;
    while (count && (static_cast<unsigned char>(text[count]) & 0xc0) == 0x80) --count;
    return count ? count : limit;  // Keep making progress on malformed UTF-8.
}

inline void field(log_cat_t category, log_level_t level, const char *name, const char *value) {
    if (!value) return;

    std::string_view remaining(value);
    while (!remaining.empty()) {
        const size_t count = chunk_bytes(remaining);
        logf(category, level, "%s%s=%.*s\n", name, remaining.data() == value ? "" : "+",
             static_cast<int>(count), remaining.data());
        remaining.remove_prefix(count);
    }
}

}  // namespace Log
