#pragma once

#include "little_endian.h"

namespace aircannect::ReportDelta8 {

// Differences wrap modulo 65536. With RLE, -127 is a repeat marker.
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

// One predictor per signal block or EDF span, independent of output chunks.
class Encoder {
public:
    static constexpr size_t MaxStepBytes = 5; // Pending run and an absolute escape.

    explicit Encoder(bool rle) : rle_(rle) {}

    size_t put(uint8_t *out, uint16_t value) {
        if (first_) {
            first_ = false;
            previous_ = value;
            LittleEndian::put_le16(out, value);
            return 2;
        }

        if (rle_ && value == previous_) {
            return ++repeats_ == 258 ? flush(out) : 0;
        }

        size_t used = flush(out);
        used += put_delta(out + used, value, previous_, rle_);
        previous_ = value;
        return used;
    }

    size_t flush(uint8_t *out) {
        const auto used = put_repeats(out, repeats_);
        repeats_ = 0;
        return used;
    }

private:
    bool rle_;
    bool first_ = true;
    uint16_t previous_ = 0;
    unsigned repeats_ = 0;
};

inline size_t encode_block(uint8_t *out, const uint8_t *in, size_t bytes) {
    Encoder encoder(true);
    size_t used = 0;
    for (size_t i = 0; i < bytes; i += 2) {
        used += encoder.put(out + used, LittleEndian::get_le16(in + i));
    }
    return used + encoder.flush(out + used);
}

}  // namespace aircannect::ReportDelta8
