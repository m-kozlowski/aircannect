#pragma once

#include <array>
#include <cstring>
#include <string>

#include "hex_util.h"
#include "large_allocator.h"

namespace aircannect {

struct ExportAccount {
    std::array<uint8_t, 32> fingerprint{};
};

struct ExportUuid {
    char text[37]{};
    bool assign(const char *value, size_t length);
};

using ExportText = std::basic_string<char, std::char_traits<char>, LargeAllocator<char>>;

inline bool ExportUuid::assign(const char *value, size_t length) {
    if (!value || length != sizeof(text) - 1) return false;
    for (size_t i = 0; i < length; ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? value[i] != '-' : hex_nibble(value[i]) < 0) return false;
    }

    memcpy(text, value, length);
    text[length] = 0;
    return true;
}

}  // namespace aircannect
