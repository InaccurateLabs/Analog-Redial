/* ima_adpcm.h -- IMA ADPCM, 4 bits a sample, for the half-size voice packs of 8 MB boards
 * (bringup/gen_weather_pack.py writes them; its tables and steps must stay the same as these).
 * A bare stream, not the standard WAV kind that is cut into blocks: each clip starts from a
 * zeroed state, two samples to a byte, the low nibble first. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define IMA_PACK_FORMAT 0xAD04   /* the pack's WAV format tag: ours alone */

typedef struct {
    int32_t pred;
    int32_t index;
} ima_state_t;

static inline int16_t ima_decode_nibble(ima_state_t *s, uint8_t code)
{
    static const int16_t STEP[89] = {
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21,
        23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
        73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209,
        230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
        724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
        2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484,
        7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
        22385, 24623, 27086, 29794, 32767,
    };
    static const int8_t INDEX[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
    int32_t step = STEP[s->index];
    int32_t d = step >> 3;
    if (code & 4) d += step;
    if (code & 2) d += step >> 1;
    if (code & 1) d += step >> 2;
    int32_t p = (code & 8) ? s->pred - d : s->pred + d;
    s->pred = p > 32767 ? 32767 : p < -32768 ? -32768 : p;
    int32_t i = s->index + INDEX[code & 7];
    s->index = i < 0 ? 0 : i > 88 ? 88 : i;
    return (int16_t)s->pred;
}

/* n bytes to 2n samples. In place works if `in` is the last quarter of `out` (writing a pair
 * never reaches a byte that hasn't been read). */
static inline void ima_decode(ima_state_t *s, const uint8_t *in, size_t n, int16_t *out)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t b = in[i];
        out[2 * i]     = ima_decode_nibble(s, b & 0x0F);
        out[2 * i + 1] = ima_decode_nibble(s, b >> 4);
    }
}
