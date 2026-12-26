#include "coin_bell.h"
#include <string.h>

/* round(2 * cos(2 pi f / 8000) * 16384), Q14 */
static const int32_t COEFF[COIN_BELL_BINS] = {
    19602, 20518, 18662,   /* bell: 1183.5 Hz, then 45 Hz either side (see coin_bell.h) */
    6670, 9167, 4132,      /* gong: 1739 Hz, then 100 Hz either side */
    -8820, -6317, -11269,  /* gong: 2347 Hz, then 100 Hz either side */
};

/* First half of a 356-point Hann window, Q15 (the second half mirrors it). */
static const int16_t HANN[COIN_BELL_WIN / 2 + 1] = {
    0, 3, 10, 23, 41, 64, 92, 125, 163, 206, 255, 308, 366, 429,
    498, 571, 649, 732, 820, 913, 1010, 1113, 1220, 1331, 1448, 1569, 1695, 1825,
    1960, 2100, 2243, 2392, 2544, 2701, 2862, 3028, 3197, 3371, 3549, 3730, 3916, 4106,
    4299, 4496, 4697, 4901, 5109, 5321, 5536, 5754, 5976, 6201, 6429, 6660, 6895, 7132,
    7372, 7615, 7860, 8109, 8360, 8613, 8869, 9127, 9387, 9650, 9914, 10181, 10450, 10720,
    10992, 11266, 11542, 11819, 12097, 12377, 12658, 12940, 13223, 13507, 13792, 14078, 14365, 14652,
    14940, 15228, 15517, 15806, 16095, 16384, 16673, 16962, 17251, 17540, 17828, 18116, 18403, 18690,
    18976, 19261, 19545, 19828, 20110, 20391, 20671, 20949, 21226, 21502, 21776, 22048, 22318, 22587,
    22854, 23118, 23381, 23641, 23899, 24155, 24408, 24659, 24908, 25153, 25396, 25636, 25873, 26108,
    26339, 26567, 26792, 27014, 27232, 27447, 27659, 27867, 28071, 28272, 28469, 28662, 28852, 29038,
    29219, 29397, 29571, 29740, 29906, 30067, 30224, 30376, 30525, 30668, 30808, 30943, 31073, 31199,
    31320, 31437, 31548, 31655, 31758, 31855, 31948, 32036, 32119, 32197, 32270, 32339, 32402, 32460,
    32513, 32562, 32605, 32643, 32676, 32704, 32727, 32745, 32758, 32765, 32767,
};

/* Levels are the tone's amplitude in samples, x16. Times are in steps of COIN_BELL_HOP, 22 ms. */
#define BELL_MIN     (3 * 16)
#define GONG_MIN     (3 * 16 / 2)
#define BELL_ON_MIN  8    /* clear windows a coin's ring has at least */
#define BELL_GAP     4    /* windows without it that end a ring */
#define GONG_ON_MIN  5    /* a quarter's gong lasts 9 to 12; a dime brushing past it, 3 */
#define GONG_GAP     7
#define GONG_PEAK    (5 * 16)  /* its loudest window: quarters are 10 to 44, lifting the handset 2 or 3 */
#define START_HOLD   45   /* 1 s from the start, i.e. the handset being lifted, without gongs */
#define GONG_HOLD    22   /* 0.5 s: the bell's own click isn't a quarter */
/* Windows after the strike. */
#define STEP_FROM    10   /* a second strike is looked for from 220 ms ... */
#define JUDGE_AT     26   /* ... and the coin decided at 580 ms */
#define STEP_WIN     4    /* windows compared on each side of it */
#define STEP_PCT     121  /* a rise to this that lasts is a second strike: live nickels reach 114, dimes at least 128 */
#define COIN_MIN_PCT 35   /* less than this left at the end has died away too soon to be a coin (live coins keep over 70) */

void coin_bell_init(coin_bell_det_t *d, uint32_t sample_rate)
{
    memset(d, 0, sizeof(*d));
    d->dec = sample_rate > COIN_BELL_RATE ? sample_rate / COIN_BELL_RATE : 1;
    d->filled[1] = -COIN_BELL_HOP;
    d->hold = START_HOLD;
}

static uint32_t isqrt64(uint64_t v)
{
    uint64_t r = 0, bit = 1ULL << 62;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return (uint32_t)r;
}

static uint32_t level(const coin_bell_det_t *d, int b, int k)
{
    int64_t q1 = d->q1[b][k], q2 = d->q2[b][k];
    int64_t p = q1 * q1 + q2 * q2 - ((COEFF[k] * q1) >> 14) * q2;
    return p > 0 ? isqrt64((uint64_t)p) / (COIN_BELL_WIN / 4) : 0;
}

static uint32_t mean(const uint16_t *h, int from, int to)
{
    uint32_t s = 0;
    for (int i = from; i < to; i++) s += h[i];
    return s / (uint32_t)(to - from);
}

/* Twice the median of STEP_WIN (4) levels: a click or a dip of one window doesn't count. */
static uint32_t median2(const uint16_t *h)
{
    uint32_t lo = 65535, hi = 0, sum = 0;
    for (int i = 0; i < STEP_WIN; i++) {
        sum += h[i];
        if (h[i] < lo) lo = h[i];
        if (h[i] > hi) hi = h[i];
    }
    return sum - lo - hi;
}

/* Enough of the ring has been heard: which coin? 0 while it's too soon to say, -1 if it isn't one. */
static int bell_coin(const coin_bell_det_t *d)
{
    if (d->on < BELL_ON_MIN) return 0;
    uint16_t peak = 0;
    for (int i = 0; i < d->n; i++) if (d->hist[i] > peak) peak = d->hist[i];
    int s = 0;                                   /* the strike: a scrape may come first */
    while (d->hist[s] * 5 < peak * 2) s++;
    if (s + JUDGE_AT > d->n) return 0;
    const uint16_t *h = d->hist + s;
    if (mean(h, STEP_FROM, JUDGE_AT) * 100 < mean(h, 0, STEP_FROM) * COIN_MIN_PCT) return -1;
    /* The window before the rise is skipped: the strike often dips the level first. */
    for (int i = STEP_FROM; i + STEP_WIN <= JUDGE_AT; i++)
        if (median2(h + i) * 100 >= median2(h + i - STEP_WIN - 1) * STEP_PCT) return 10;
    return 5;
}

static int end_window(coin_bell_det_t *d, int b)
{
    uint32_t v[COIN_BELL_BINS];
    for (int k = 0; k < COIN_BELL_BINS; k++) v[k] = level(d, b, k);
    int result = 0;

    bool bell = v[0] >= BELL_MIN && v[0] * 4 > (v[1] + v[2]) * 5;   /* 2.5x its neighbours' mean */
    if (bell || d->n) {
        if (d->n < COIN_BELL_HIST) {
            d->hist[d->n++] = v[0] > 65535 ? 65535 : (uint16_t)v[0];
            if (bell) d->on++;
        }
        d->gap = bell ? 0 : d->gap + 1;
        if (!d->done) {
            result = bell_coin(d);
            if (result) { d->done = true; d->hold = GONG_HOLD; d->heard = d->n; }
            if (result < 0) result = 0;
        }
        /* Once it's clearly the bell, wait until it has been judged: distortion can hide its tail. */
        if (d->gap >= BELL_GAP && (d->done || d->on < BELL_ON_MIN)) {
            if (!d->done && d->on >= BELL_ON_MIN / 2) d->heard = d->n;   /* too short for a coin */
            d->n = d->on = d->gap = 0;
            d->done = false;
        }
    }

    bool gong = v[3] >= GONG_MIN && v[6] >= GONG_MIN && v[3] > v[0] &&
                v[3] > v[4] + v[5] && v[6] > v[7] + v[8];              /* 2x each one's neighbours' mean */
    if (d->hold) {
        d->hold--;
        d->gong_on = d->gong_gap = 0;
        d->gong_peak = 0;
    } else if (gong) {
        d->gong_gap = 0;
        if (d->gong_on < 255) d->gong_on++;
        if (v[3] > d->gong_peak) d->gong_peak = v[3] > 65535 ? 65535 : (uint16_t)v[3];
    } else if (d->gong_on && ++d->gong_gap >= GONG_GAP) {
        if (d->gong_on >= GONG_ON_MIN && d->gong_peak >= GONG_PEAK && !result) {
            result = 25;
            d->gong_heard = d->gong_on;
            d->gong_level = d->gong_peak;
        }
        d->gong_on = d->gong_gap = 0;
        d->gong_peak = 0;
    }
    return result;
}

int coin_bell_push(coin_bell_det_t *d, const int16_t *samples, size_t n)
{
    int result = 0;
    for (size_t i = 0; i < n; i++) {
        d->dec_acc += samples[i];
        if (++d->dec_n < d->dec) continue;
        int32_t in = d->dec_acc * 16 / (int32_t)d->dec;
        d->dec_acc = 0;
        d->dec_n = 0;
        for (int b = 0; b < 2; b++) {
            int at = d->filled[b]++;
            if (at < 0) continue;                /* the second set starts half a window later */
            int32_t x = (int32_t)(((int64_t)in * HANN[at <= COIN_BELL_HOP ? at : COIN_BELL_WIN - at]) >> 15);
            int32_t *q1 = d->q1[b], *q2 = d->q2[b];
            for (int k = 0; k < COIN_BELL_BINS; k++) {
                int32_t q0 = (int32_t)(((int64_t)COEFF[k] * q1[k]) >> 14) - q2[k] + x;
                q2[k] = q1[k];
                q1[k] = q0;
            }
            if (at + 1 == COIN_BELL_WIN) {
                int r = end_window(d, b);
                if (r) result = r;
                memset(d->q1[b], 0, sizeof(d->q1[b]));
                memset(d->q2[b], 0, sizeof(d->q2[b]));
                d->filled[b] = 0;
            }
        }
    }
    return result;
}
