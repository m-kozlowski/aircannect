#include "memory_manager.h"

#include <cstring>
#include <esp_heap_caps_init.h>

namespace {
bool reserved = false;
}

extern "C" {
extern uint8_t _ac_psram_bss_start[], _ac_psram_bss_end[];
esp_err_t __real_heap_caps_add_region_with_caps(const uint32_t caps[],
                                                intptr_t start, intptr_t end);

// The precompiled SDK does not reserve or clear external BSS. Only take
// the prefix if the mapped PSRAM actually starts at the linked address.
esp_err_t __wrap_heap_caps_add_region_with_caps(const uint32_t caps[],
                                                intptr_t start, intptr_t end) {
    const auto first = reinterpret_cast<intptr_t>(_ac_psram_bss_start);
    const auto limit = reinterpret_cast<intptr_t>(_ac_psram_bss_end);
    if (start != first || end <= limit || !caps || !(caps[0] & MALLOC_CAP_SPIRAM)) {
        return __real_heap_caps_add_region_with_caps(caps, start, end);
    }

    const esp_err_t result = __real_heap_caps_add_region_with_caps(caps, limit, end);
    if (result == ESP_OK) {
        std::memset(_ac_psram_bss_start, 0, limit - first);
        reserved = true;
    }
    return result;
}
}  // extern "C"

bool aircannect::Memory::psram_bss_ready() {
    return reserved;
}
