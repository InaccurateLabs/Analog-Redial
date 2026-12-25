/*
 * coin_bell.h -- hears coins in a Western Electric 3-slot payphone. There are no
 * tones: a nickel strikes a bell once, a dime strikes it twice about 0.2 s apart,
 * and a quarter strikes a gong. The phone's own pickup puts that on the line.
 *
 * Pitches and timing were measured on one phone (a 233), so another phone's bell
 * may need other numbers. No ESP-IDF in here: firmware/test/host runs it on
 * synthetic strikes and, when given files, on recordings.
 *
 * Nickel or dime: the second strike lands while the first still rings, and may add
 * to it or partly cancel it, so strikes aren't counted. A nickel leaves the bell
 * and damps it about 0.25 s after the strike; a dime is still ringing it then. So
 * the bell's level after that point is compared with its level before.
 * On 30 recorded coins this got 29 right: one dime, with clicks over it, read as a
 * nickel. Pennies, speech and handling the phone gave no coins.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COIN_BELL_RATE 8000   /* analysis rate, after averaging the input down */
#define COIN_BELL_WIN  160    /* 20 ms windows */
#define COIN_BELL_BINS 9      /* the bell, two gong partials, and each one's two neighbours */
#define COIN_BELL_HIST 48     /* windows of bell level kept while it rings */

typedef struct {
    uint32_t dec, dec_n;      /* input samples averaged into one analysis sample */
    int32_t  dec_acc;
    int32_t  q1[COIN_BELL_BINS], q2[COIN_BELL_BINS];
    uint16_t filled;
    uint16_t hist[COIN_BELL_HIST];   /* the bell's level since it started */
    uint8_t  n;               /* windows in hist; 0 = not ringing */
    uint8_t  on;              /* of those, windows that were clearly the bell */
    uint8_t  gap;             /* windows since the last clear one */
    bool     done;            /* this ring has been counted */
    uint8_t  gong_on, gong_gap;
    uint8_t  hold;            /* windows left in which a gong isn't counted (after a bell) */
} coin_bell_det_t;

void coin_bell_init(coin_bell_det_t *d, uint32_t sample_rate);

/* Push mono PCM at the rate given to coin_bell_init(). Returns 0 most of the time,
 * and a coin's value in cents (5, 10, 25) about half a second after it strikes. */
int coin_bell_push(coin_bell_det_t *d, const int16_t *samples, size_t n);

#ifdef __cplusplus
}
#endif
