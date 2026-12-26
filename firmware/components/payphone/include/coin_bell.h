/*
 * coin_bell.h -- hears coins in a Western Electric 3-slot payphone. There are no
 * tones: a nickel strikes a bell once, a dime strikes it twice,
 * and a quarter strikes a gong. The phone's own pickup puts that on the line.
 *
 * Pitches and timing were measured on one phone (a 233), so another phone's bell
 * may need other numbers. No ESP-IDF in here: firmware/test/host runs it on
 * synthetic strikes and, when given files, on recordings.
 *
 * Nickel or dime: the dime's second strike lands about 0.4 s after the first, while the
 * bell still rings, and lifts its level for good. A nickel's level only falls, apart from
 * clicks. Loudness says nothing: it depends on how the coin was dropped. The limits come
 * from 16 coins on the live line (8 of each, in the host test); 16 more, pennies included, were then all read right. Don't set them from dial 211
 * recordings: the recorder's automatic gain drops at the click after each coin and
 * reshapes the ring.
 *
 * Dial tone is on the line while coins drop, and a coin jolts the phone enough to
 * distort it. That makes tones of its own at 1140 and 1230 Hz (2 x 350 + 440 and
 * 350 + 2 x 440), 45 Hz either side of the bell. The window is long enough to tell
 * them apart: 44.5 ms, whose nulls are 45 Hz out, which is also where the bell's two
 * neighbours are measured. Windows overlap by half, so there are two sets of filters.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COIN_BELL_RATE 8000   /* analysis rate, after averaging the input down */
#define COIN_BELL_WIN  356    /* 44.5 ms windows ... */
#define COIN_BELL_HOP  (COIN_BELL_WIN / 2)   /* ... one every 22 ms */
#define COIN_BELL_BINS 9      /* the bell, two gong partials, and each one's two neighbours */
#define COIN_BELL_HIST 48     /* windows of bell level kept while it rings */

typedef struct {
    uint32_t dec, dec_n;      /* input samples averaged into one analysis sample */
    int32_t  dec_acc;
    int32_t  q1[2][COIN_BELL_BINS], q2[2][COIN_BELL_BINS];
    int16_t  filled[2];
    uint16_t hist[COIN_BELL_HIST];   /* the bell's level since it started (kept until the next ring) */
    uint8_t  n;               /* windows in hist; 0 = not ringing */
    uint8_t  on;              /* of those, windows that were clearly the bell */
    uint8_t  gap;             /* windows since the last clear one */
    bool     done;            /* this ring has been counted */
    uint8_t  heard;           /* set when a ring has been judged: windows in hist, for the log (the caller clears it) */
    uint8_t  gong_on, gong_gap;
    uint16_t gong_peak;
    uint8_t  gong_heard;      /* the last quarter's windows and level, for the log */
    uint16_t gong_level;
    uint8_t  hold;            /* windows left in which a gong isn't counted (after a bell) */
} coin_bell_det_t;

/* Also at each pickup: lifting the handset can jolt the gong, so quarters aren't heard for the first second. */
void coin_bell_init(coin_bell_det_t *d, uint32_t sample_rate);

/* Push mono PCM at the rate given to coin_bell_init(). Returns 0 most of the time,
 * and a coin's value in cents (5, 10, 25) about 0.6 s after it strikes. */
int coin_bell_push(coin_bell_det_t *d, const int16_t *samples, size_t n);

#ifdef __cplusplus
}
#endif
