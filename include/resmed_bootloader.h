#pragma once

#include <optional>
#include <stdint.h>
#include <string_view>

namespace aircannect {

constexpr uint8_t OpenFgblRequireSignedRegions = 0x02;
constexpr uint8_t OpenFgblDenyBootloader0005 = 0x04;

// BootloaderIdentifier describes compatibility. Only the optional APPL
// provider or a service INFO reply identifies a running OpenFGBL build.
struct ResmedBootloaderInfo {
    char openfgbl_version[12] = {};
    std::optional<uint8_t> policy;
    std::optional<bool> boot_info;
    std::optional<bool> secure_area;
    std::optional<uint32_t> skf;
    bool unsupported_policy = false;
    bool queried = false;
};

inline bool openfgbl_version_valid(std::string_view text) {
    for (unsigned field = 0; field < 3; ++field) {
        const size_t end = text.find('.');
        const auto part = text.substr(0, end);
        if (part.empty() || part.size() > 3) return false;

        unsigned value = 0;
        for (char c : part) {
            if (c < '0' || c > '9') return false;
            value = value * 10 + (c - '0');
        }
        if (value > 255) return false;

        if (end == text.npos) return field == 2;
        text.remove_prefix(end + 1);
    }
    return false;
}

}  // namespace aircannect
