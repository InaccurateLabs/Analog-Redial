/*
 * pulse_test.h -- the guided rotary dial test: time what a dial really sends
 * for a few known digits, and work out the pulse limits that fit it. No
 * ESP-IDF in here (firmware/test/host drives it with made-up dials);
 * ag1170.c supplies the edges, telephony.c owns the session, webui the card.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What the pulse decoder accepts, per line. */
typedef struct {
    uint16_t min_ms;   /* loop open at least this long: a pulse (shorter is contact bounce) */
    uint16_t max_ms;   /* loop open at most this long: a pulse */
    uint16_t gap_ms;   /* loop closed this long after a pulse: the digit is complete */
} pulse_timing_t;

#define PULSE_TIMING_DEFAULT ((pulse_timing_t){ 15, 120, 300 })
/* max_ms stays well under the 500 ms that counts as hanging up. */
#define PULSE_MIN_LO 5
#define PULSE_MIN_HI 60
#define PULSE_MAX_LO 80
#define PULSE_MAX_HI 250
#define PULSE_GAP_LO 200
#define PULSE_GAP_HI 600
bool pulse_timing_valid(const pulse_timing_t *t);

#define PULSE_TEST_STEPS 6
#define PULSE_TEST_EDGES 16   /* loop breaks kept per step: a 0 is 10, plus bounces */

typedef struct {
    uint16_t break_ms;   /* how long the loop was open */
    uint16_t make_ms;    /* how long it was closed before that */
} pulse_test_edge_t;

typedef struct {
    volatile int  idx;        /* which step, PULSE_TEST_STEPS = finished */
    volatile bool skip;       /* set by another task: give up on this digit */
    volatile bool closed;     /* the loop is closed (off-hook, between pulses) */
    volatile uint32_t closed_at_ms;
    bool    real;             /* this step has seen a break long enough to be a pulse */
    uint8_t n[PULSE_TEST_STEPS];
    uint8_t dropped[PULSE_TEST_STEPS];   /* breaks beyond PULSE_TEST_EDGES */
    pulse_test_edge_t e[PULSE_TEST_STEPS][PULSE_TEST_EDGES];
} pulse_test_capture_t;

typedef enum {
    PULSE_VERDICT_GOOD = 0, /* the standard limits fit this dial with room to spare */
    PULSE_VERDICT_TUNED,    /* the recommended limits fit it */
    PULSE_VERDICT_SLOW,     /* its pulses are longer than any setting can accept */
    PULSE_VERDICT_UNCLEAR,  /* too few digits came out as dialed to measure */
} pulse_verdict_t;

typedef struct {
    uint8_t digit;        /* the digit asked for, 0-9 */
    uint8_t breaks;       /* loop breaks seen, bounces included; 0 = skipped */
    bool    good;         /* its pulses could be told apart and counted right */
    uint8_t count_cur;    /* pulses the current limits count */
    uint8_t count_rec;    /* pulses the recommended limits count */
    uint16_t break_min, break_max;   /* its pulses, ms (good steps only) */
} pulse_test_step_result_t;

typedef struct {
    pulse_verdict_t verdict;
    int      good_steps, pulses;
    uint16_t break_min, break_max, break_avg;   /* over every good step */
    uint16_t make_min, make_max, make_avg;      /* closed time between pulses of one digit */
    uint16_t bounce_max;                        /* longest break that wasn't a pulse */
    uint16_t pps10;                             /* pulses a second, x10 */
    uint8_t  break_pct;                         /* break / (break + make) */
    pulse_timing_t current, recommended;
    pulse_test_step_result_t steps[PULSE_TEST_STEPS];
} pulse_test_result_t;

/* The digit to dial at each step. */
int pulse_test_digit(int idx);

void pulse_test_init(pulse_test_capture_t *c);
/* For every hook level the decoder commits while off-hook: level 1 = the loop
 * closed after being open for held_ms, 0 = it opened after being closed that long. */
void pulse_test_on_level(pulse_test_capture_t *c, int level, uint32_t held_ms, uint32_t now_ms);
/* Called often from another task: moves to the next digit once the dial has come to rest. */
void pulse_test_tick(pulse_test_capture_t *c, uint32_t now_ms);

void pulse_test_analyze(const pulse_test_capture_t *c, const pulse_timing_t *current, pulse_test_result_t *r);

#ifdef __cplusplus
}
#endif
