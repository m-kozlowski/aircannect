#pragma once

#include "little_endian.h"

namespace aircannect::ReportDelta8 {

// Differences wrap modulo 65536. Windows reserve only -128; signal
// blocks also reserve -127 for a run of repeated words.
inline size_t put_delta(uint8_t *out, uint16_t value, uint16_t previous, bool rle) {
    const uint16_t delta = value - previous;
    const unsigned bias = rle ? 126 : 127;
    if (static_cast<uint16_t>(delta + bias) <= 127 + bias) {
        out[0] = static_cast<uint8_t>(delta);
        return 1;
    }

    out[0] = 0x80;
    LittleEndian::put_le16(out + 1, value);
    return 3;
}

inline size_t put_repeats(uint8_t *out, unsigned count) {
    if (count < 3) {
        if (count) out[0] = 0;
        if (count == 2) out[1] = 0;
        return count;
    }

    out[0] = 0x81;
    out[1] = static_cast<uint8_t>(count - 3);
    return 2;
}

// Each present quarter restarts the predictor, including after a gap.
inline size_t encode_block(uint8_t *out, const uint8_t *in, size_t bytes) {
    uint16_t previous = LittleEndian::get_le16(in);
    LittleEndian::put_le16(out, previous);
    size_t used = 2;
    unsigned repeats = 0;

    for (size_t i = 2; i < bytes; i += 2) {
        const uint16_t value = LittleEndian::get_le16(in + i);
        if (value == previous) {
            if (++repeats == 258) {
                used += put_repeats(out + used, repeats);
                repeats = 0;
            }
            continue;
        }

        if (repeats) {
            used += put_repeats(out + used, repeats);
            repeats = 0;
        }
        used += put_delta(out + used, value, previous, true);
        previous = value;
    }
    return used + put_repeats(out + used, repeats);
}

}  // namespace aircannect::ReportDelta8
