// G.711 A-law conversion (ITU-T G.711), 16-bit linear PCM <-> 8-bit A-law.
#pragma once

#include <stdint.h>

static inline uint8_t g711_alaw_encode(int16_t pcm)
{
    int     value = pcm >> 3;  // A-law uses 13 bits
    uint8_t mask = 0xD5;       // Positive sample: sign bit set, even bits inverted
    int     segment = 0;

    if (value < 0) {
        mask = 0x55;
        value = -value - 1;
    }
    while (segment < 8 && value >= (0x20 << segment)) {
        segment++;
    }
    if (segment == 8) {
        return 0x7F ^ mask;
    }
    return ((segment << 4) | ((value >> (segment < 2 ? 1 : segment)) & 0x0F)) ^ mask;
}

static inline int16_t g711_alaw_decode(uint8_t alaw)
{
    alaw ^= 0x55;
    int value = (alaw & 0x0F) << 4;
    int segment = (alaw & 0x70) >> 4;

    if (segment == 0) {
        value += 8;
    } else {
        value = (value + 0x108) << (segment - 1);
    }
    return (alaw & 0x80) ? value : -value;
}
