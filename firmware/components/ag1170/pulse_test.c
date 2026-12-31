/* pulse_test.c -- see pulse_test.h. */
#include "pulse_test.h"
#include <string.h>

/* 3 6 9 0 1 0: short and long trains, and the 0 twice because a dial slows
 * most over its longest run. 39 pulses. */
static const uint8_t DIGITS[PULSE_TEST_STEPS] = { 3, 6, 9, 0, 1, 0 };

#define REAL_MS   20    /* a break this long is a pulse, not the bounce as the dial leaves rest */
#define REST_MS   800   /* closed this long after a pulse: the dial is back at rest */
#define BOUNCE_HI 40    /* a break can only be called bounce below this */
#define MIN_GOOD  4     /* digits that must come out right before recommending anything */

bool pulse_timing_valid(const pulse_timing_t *t)
{
    return t->min_ms >= PULSE_MIN_LO && t->min_ms <= PULSE_MIN_HI &&
           t->max_ms >= PULSE_MAX_LO && t->max_ms <= PULSE_MAX_HI &&
           t->gap_ms >= PULSE_GAP_LO && t->gap_ms <= PULSE_GAP_HI;
}

int pulse_test_digit(int idx)
{
    return idx >= 0 && idx < PULSE_TEST_STEPS ? DIGITS[idx] : 0;
}

void pulse_test_init(pulse_test_capture_t *c)
{
    memset(c, 0, sizeof(*c));
    c->closed = true;
}

static uint16_t clamp16(uint32_t v) { return v > 65535 ? 65535 : (uint16_t)v; }

void pulse_test_on_level(pulse_test_capture_t *c, int level, uint32_t held_ms, uint32_t now_ms)
{
    int s = c->idx;
    if (s >= PULSE_TEST_STEPS) return;
    if (!level) {   /* opened: remember how long it had been closed */
        c->closed = false;
        if (c->n[s] < PULSE_TEST_EDGES) c->e[s][c->n[s]].make_ms = clamp16(held_ms);
        return;
    }
    c->closed_at_ms = now_ms;
    c->closed = true;
    if (c->n[s] < PULSE_TEST_EDGES) c->e[s][c->n[s]++].break_ms = clamp16(held_ms);
    else if (c->dropped[s] < 255) c->dropped[s]++;
    if (held_ms >= REAL_MS) c->real = true;
}

void pulse_test_tick(pulse_test_capture_t *c, uint32_t now_ms)
{
    int s = c->idx;
    if (s >= PULSE_TEST_STEPS) return;
    bool rest = c->real && c->closed && (uint32_t)(now_ms - c->closed_at_ms) >= REST_MS;
    if (!rest && !c->skip) return;
    if (c->skip) c->n[s] = 0;   /* a skipped digit isn't measured */
    c->skip = false;
    c->real = false;
    c->idx = s + 1;
}

static int count_in(const pulse_test_capture_t *c, int s, const pulse_timing_t *t)
{
    int k = 0;
    for (int i = 0; i < c->n[s]; i++)
        if (c->e[s][i].break_ms >= t->min_ms && c->e[s][i].break_ms <= t->max_ms) k++;
    return k;
}

static uint16_t round_up(uint32_t v, uint32_t step) { return (uint16_t)((v + step - 1) / step * step); }

void pulse_test_analyze(const pulse_test_capture_t *c, const pulse_timing_t *current, pulse_test_result_t *r)
{
    const pulse_timing_t std = PULSE_TIMING_DEFAULT;
    memset(r, 0, sizeof(*r));
    r->current = *current;
    r->recommended = *current;
    r->verdict = PULSE_VERDICT_UNCLEAR;
    uint32_t bsum = 0, msum = 0;
    int makes = 0;
    r->break_min = r->make_min = 65535;

    for (int s = 0; s < PULSE_TEST_STEPS; s++) {
        pulse_test_step_result_t *sr = &r->steps[s];
        int n = c->n[s], want = DIGITS[s] ? DIGITS[s] : 10;
        sr->digit = DIGITS[s];
        sr->breaks = (uint8_t)n;
        sr->count_cur = (uint8_t)count_in(c, s, current);
        if (!n || n < want || c->dropped[s]) continue;

        /* The `want` longest breaks are the pulses if everything else is clearly shorter. */
        uint16_t cut = 65535, rest = 0;   /* the shortest pulse, the longest of the others */
        bool is_pulse[PULSE_TEST_EDGES];
        for (int i = 0; i < n; i++) {
            int longer = 0;   /* ties: the earlier one ranks first */
            for (int j = 0; j < n; j++)
                if (c->e[s][j].break_ms > c->e[s][i].break_ms ||
                    (c->e[s][j].break_ms == c->e[s][i].break_ms && j < i)) longer++;
            uint16_t b = c->e[s][i].break_ms;
            is_pulse[i] = longer < want;
            if (is_pulse[i]) { if (b < cut) cut = b; }
            else if (b > rest) rest = b;
        }
        if (n > want && (rest >= BOUNCE_HI || cut < 2 * rest)) continue;

        sr->good = true;
        sr->break_min = 65535;
        bool prev = false;
        for (int i = 0; i < n; i++) {
            uint16_t b = c->e[s][i].break_ms;
            if (!is_pulse[i]) { prev = false; continue; }
            if (b < sr->break_min) sr->break_min = b;
            if (b > sr->break_max) sr->break_max = b;
            bsum += b;
            if (prev) {
                uint16_t m = c->e[s][i].make_ms;
                if (m < r->make_min) r->make_min = m;
                if (m > r->make_max) r->make_max = m;
                msum += m;
                makes++;
            }
            prev = true;
        }
        if (rest > r->bounce_max) r->bounce_max = rest;
        if (sr->break_min < r->break_min) r->break_min = sr->break_min;
        if (sr->break_max > r->break_max) r->break_max = sr->break_max;
        r->good_steps++;
        r->pulses += want;
    }
    if (!r->good_steps) r->break_min = 0;
    if (!makes) r->make_min = 0;
    if (r->pulses) r->break_avg = (uint16_t)(bsum / (uint32_t)r->pulses);
    if (makes) r->make_avg = (uint16_t)(msum / (uint32_t)makes);
    if (r->break_avg && r->make_avg) {
        r->pps10 = (uint16_t)(10000u / (uint32_t)(r->break_avg + r->make_avg));
        r->break_pct = (uint8_t)(100u * r->break_avg / (uint32_t)(r->break_avg + r->make_avg));
    }

    if (r->good_steps >= MIN_GOOD) {
        pulse_timing_t t = std;
        /* Room above the longest pulse for a dial that slows with cold or age; never tighter than standard. */
        uint32_t room = r->break_max / 4 > 20 ? r->break_max / 4 : 20;
        uint16_t max = round_up(r->break_max + room, 10);
        if (max > t.max_ms) t.max_ms = max;
        bool slow = t.max_ms > PULSE_MAX_HI;
        if (slow) t.max_ms = PULSE_MAX_HI;
        /* Halfway between the longest bounce and the shortest pulse, when the standard 15 isn't clear of both. */
        if (r->bounce_max >= 10 || r->break_min < 25) {
            uint16_t mid = (uint16_t)((r->bounce_max + r->break_min) / 2);
            t.min_ms = mid < PULSE_MIN_LO ? PULSE_MIN_LO : mid > PULSE_MIN_HI ? PULSE_MIN_HI : mid;
        }
        /* The quiet that ends a digit must be clearly longer than the gap between two pulses. */
        if (r->make_max * 2 > t.gap_ms) {
            uint16_t g = round_up((uint32_t)r->make_max * 5 / 2, 50);
            t.gap_ms = g > PULSE_GAP_HI ? PULSE_GAP_HI : g;
        }
        r->recommended = t;
        r->verdict = slow ? PULSE_VERDICT_SLOW
                   : memcmp(&t, &std, sizeof(t)) == 0 ? PULSE_VERDICT_GOOD : PULSE_VERDICT_TUNED;
    }
    for (int s = 0; s < PULSE_TEST_STEPS; s++)
        r->steps[s].count_rec = (uint8_t)count_in(c, s, &r->recommended);
}
