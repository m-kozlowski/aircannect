#pragma once

#include <stdint.h>

namespace aircannect {

enum class ExportStep : uint8_t {
    Idle,
    Working,
    Waiting,
};

constexpr uint32_t EXPORT_TLS_HEAP_RETRY_MS = 10 * 1000;

constexpr uint32_t export_retry_backoff_ms(uint8_t attempt) {
    constexpr uint32_t minute = 60 * 1000;
    return attempt == 0 ? 15 * minute : attempt == 1 ? 60 * minute : 360 * minute;
}

}  // namespace aircannect
