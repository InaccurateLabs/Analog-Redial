#include "coin_bell.h"
#include <string.h>

/* round(2 * cos(2 pi f / 8000) * 16384), Q14 */
static const int32_t COEFF[COIN_BELL_BINS] = {
    19602, 22553, 16380,   /* bell: 1183.5 Hz, then 150 Hz either side */
    6670, 9167, 4132,   /* gong: 1739 Hz, then 100 Hz either side */
    -8820, -6317, -11269,   /* gong: 2347 Hz, then 100 Hz either side */
};

/* First half of a 160-point Hann window, Q15 (the second half mirrors it). */
static const int16_t HANN[COIN_BELL_WIN / 2] = {
    3, 28, 79, 155, 255, 381, 531, 705, 904, 1127,
    1373, 1642, 1935, 2249, 2585, 2942, 3321, 3719, 4137, 4573,
    5028, 5501, 5990, 6495, 7016, 7551, 8099, 8660, 9234, 9818,
    10412, 11016, 11628, 12247, 12872, 13503, 14139, 14778, 15419, 16062,
    16705, 17348, 17989, 18628, 19264, 19895, 20520, 21139, 21751, 22355,
    22949, 23533, 24107, 24668, 25216, 25751, 26272, 26777, 27266, 27739,
    28194, 28630, 29048, 29446, 29825, 30182, 30518, 30832, 31125, 31394,
    31640, 31863, 32062, 32236, 32386, 32512, 32612, 32688, 32739, 32764,
};

/* Levels are the tone's amplitude in samples, x16. */
#define BELL_MIN     (3 * 16)
#define GONG_MIN     (3 * 16 / 2)
#define BELL_ON_MIN  20   /* clear windows a coin's ring has at least; a knock on the housing has under 15 */
#define BELL_GAP     6    /* windows without it that end a ring */
#define GONG_ON_MIN  2
#define GONG_GAP     8
#define GONG_HOLD    25   /* 0.5 s: the bell's own click isn't a quarter */
/* Windows after the strike that are compared: 120-200 ms, and 260-420 ms. */
#define EARLY_FROM   6
#define EARLY_TO     10
#define LATE_FROM    13
#define LATE_TO      21
#define DIME_MIN_PCT 54   /* late level, as a share of early, that makes it a dime */

void coin_bell_init(coin_bell_det_t *d, uint32_t sample_rate)
{
    memset(d, 0, sizeof(*d));
    d->dec = sample_rate > COIN_BELL_RATE ? sample_rate / COIN_BELL_RATE : 1;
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

static uint32_t level(const coin_bell_det_t *d, int k)
{
    int64_t q1 = d->q1[k], q2 = d->q2[k];
    int64_t p = q1 * q1 + q2 * q2 - ((COEFF[k] * q1) >> 14) * q2;
    return p > 0 ? isqrt64((uint64_t)p) / (COIN_BELL_WIN / 4) : 0;
}

static uint32_t mean(const uint16_t *h, int from, int to)
{
    uint32_t s = 0;
    for (int i = from; i < to; i++) s += h[i];
    return s / (uint32_t)(to - from);
}

/* Enough of the ring has been heard: which coin? 0 while it's too soon to say. */
static int bell_coin(const coin_bell_det_t *d)
{
    if (d->on < BELL_ON_MIN) return 0;
    uint16_t peak = 0;
    for (int i = 0; i < d->n; i++) if (d->hist[i] > peak) peak = d->hist[i];
    int s = 0;                                   /* the strike: a scrape may come first */
    while (d->hist[s] * 5 < peak * 2) s++;
    if (s + LATE_TO > d->n) return 0;
    uint32_t early = mean(d->hist, s + EARLY_FROM, s + EARLY_TO);
    uint32_t late = mean(d->hist, s + LATE_FROM, s + LATE_TO);
    return late * 100 >= early * DIME_MIN_PCT ? 10 : 5;
}

static int end_window(coin_bell_det_t *d)
{
    uint32_t v[COIN_BELL_BINS];
    for (int k = 0; k < COIN_BELL_BINS; k++) v[k] = level(d, k);
    int result = 0;

    bool bell = v[0] >= BELL_MIN && v[0] * 4 > (v[1] + v[2]) * 5;     /* 2.5x its neighbours' mean */
    if (bell || d->n) {
        if (d->n < COIN_BELL_HIST) {
            d->hist[d->n++] = v[0] > 65535 ? 65535 : (uint16_t)v[0];
            if (bell) d->on++;
        }
        d->gap = bell ? 0 : d->gap + 1;
        if (!d->done) {
            result = bell_coin(d);
            if (result) { d->done = true; d->hold = GONG_HOLD; }
        }
        if (d->gap >= BELL_GAP) {
            d->n = d->on = d->gap = 0;
            d->done = false;
        }
    }

    bool gong = v[3] >= GONG_MIN && v[6] >= GONG_MIN && v[3] > v[0] &&
                v[3] > v[4] + v[5] && v[6] > v[7] + v[8];              /* 2x each one's neighbours' mean */
    if (d->hold) {
        d->hold--;
        d->gong_on = d->gong_gap = 0;
    } else if (gong) {
        d->gong_gap = 0;
        if (d->gong_on < 255) d->gong_on++;
    } else if (d->gong_on && ++d->gong_gap >= GONG_GAP) {
        if (d->gong_on >= GONG_ON_MIN && !result) result = 25;
        d->gong_on = d->gong_gap = 0;
    }
    return result;
}

int coin_bell_push(coin_bell_det_t *d, const int16_t *samples, size_t n)
{
    int result = 0;
    for (size_t i = 0; i < n; i++) {
        d->dec_acc += samples[i];
        if (++d->dec_n < d->dec) continue;
        int32_t x = d->dec_acc * 16 / (int32_t)d->dec;
        d->dec_acc = 0;
        d->dec_n = 0;
        int h = d->filled < COIN_BELL_WIN / 2 ? d->filled : COIN_BELL_WIN - 1 - d->filled;
        x = (int32_t)(((int64_t)x * HANN[h]) >> 15);
        for (int k = 0; k < COIN_BELL_BINS; k++) {
            int32_t q0 = (int32_t)(((int64_t)COEFF[k] * d->q1[k]) >> 14) - d->q2[k] + x;
            d->q2[k] = d->q1[k];
            d->q1[k] = q0;
        }
        if (++d->filled == COIN_BELL_WIN) {
            int r = end_window(d);
            if (r) result = r;
            memset(d->q1, 0, sizeof(d->q1));
            memset(d->q2, 0, sizeof(d->q2));
            d->filled = 0;
        }
    }
    return result;
}
