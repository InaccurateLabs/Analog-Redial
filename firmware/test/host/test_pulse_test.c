/* Host test for the rotary dial test's analysis (components/ag1170/pulse_test.c). */
#include "pulse_test.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

typedef struct { int brk, make, jitter, bounce; int slowdown; } dial_t;

/* Dials every test digit on a made-up dial; `wrong` >= 0 dials one pulse short at that step. */
static void run(pulse_test_capture_t *c, const dial_t *d, int wrong, int skip)
{
    uint32_t now = 1000;
    pulse_test_init(c);
    for (int s = 0; s < PULSE_TEST_STEPS; s++) {
        CHECK(c->idx == s);
        if (s == skip) { c->skip = true; pulse_test_tick(c, now); continue; }
        int n = pulse_test_digit(s) ? pulse_test_digit(s) : 10;
        if (s == wrong) n--;
        uint32_t closed = 2000;   /* the pause before winding the dial */
        if (d->bounce) {          /* the dial leaving its rest */
            now += closed; pulse_test_on_level(c, 0, closed, now);
            now += (uint32_t)d->bounce; pulse_test_on_level(c, 1, (uint32_t)d->bounce, now);
            closed = 900;         /* winding it round */
            pulse_test_tick(c, now + 850);   /* a bounce alone must not end the step */
            CHECK(c->idx == s);
        }
        for (int i = 0; i < n; i++) {
            int b = d->brk + (i % 3 - 1) * d->jitter + i * d->slowdown;
            now += closed; pulse_test_on_level(c, 0, closed, now);
            now += (uint32_t)b; pulse_test_on_level(c, 1, (uint32_t)b, now);
            closed = (uint32_t)d->make;
            pulse_test_tick(c, now + 100);
            CHECK(c->idx == s);
        }
        now += 900;
        pulse_test_tick(c, now);
    }
    CHECK(c->idx == PULSE_TEST_STEPS);
}

int main(void)
{
    const pulse_timing_t std = PULSE_TIMING_DEFAULT;
    pulse_test_capture_t c;
    pulse_test_result_t r;

    /* A healthy North American dial: 60 ms break, 40 ms make. */
    run(&c, &(dial_t){ .brk = 60, .make = 40, .jitter = 2, .bounce = 4 }, -1, -1);
    pulse_test_analyze(&c, &std, &r);
    CHECK(r.verdict == PULSE_VERDICT_GOOD);
    CHECK(r.good_steps == 6 && r.pulses == 39);
    CHECK(memcmp(&r.recommended, &std, sizeof(std)) == 0);
    CHECK(r.break_min == 58 && r.break_max == 62 && r.make_min == 40 && r.make_max == 40);
    CHECK(r.pps10 >= 98 && r.pps10 <= 102 && r.break_pct >= 59 && r.break_pct <= 61);
    CHECK(r.bounce_max == 4);
    for (int s = 0; s < PULSE_TEST_STEPS; s++) {
        int want = pulse_test_digit(s) ? pulse_test_digit(s) : 10;
        CHECK(r.steps[s].good && r.steps[s].count_cur == want && r.steps[s].count_rec == want);
    }

    /* The French S63 from the forum: breaks of 127-130 ms, over the 120 ms limit. */
    run(&c, &(dial_t){ .brk = 128, .make = 66, .jitter = 2 }, -1, -1);
    pulse_test_analyze(&c, &std, &r);
    CHECK(r.verdict == PULSE_VERDICT_TUNED);
    CHECK(r.recommended.max_ms == 170 && r.recommended.min_ms == 15 && r.recommended.gap_ms == 300);
    CHECK(pulse_timing_valid(&r.recommended));
    for (int s = 0; s < PULSE_TEST_STEPS; s++) {
        int want = pulse_test_digit(s) ? pulse_test_digit(s) : 10;
        CHECK(r.steps[s].count_cur == 0 && r.steps[s].count_rec == want);
    }
    /* Run again with those limits in use: nothing more to change. */
    pulse_timing_t tuned = r.recommended;
    pulse_test_analyze(&c, &tuned, &r);
    CHECK(memcmp(&r.recommended, &tuned, sizeof(tuned)) == 0 && r.verdict == PULSE_VERDICT_TUNED);

    /* A dial that slows down over a long run: only its last pulses are over the limit. */
    run(&c, &(dial_t){ .brk = 95, .make = 50, .slowdown = 4 }, -1, -1);
    pulse_test_analyze(&c, &std, &r);
    CHECK(r.verdict == PULSE_VERDICT_TUNED && r.break_max == 131 && r.recommended.max_ms == 170);
    CHECK(r.steps[3].count_cur < 10 && r.steps[3].count_rec == 10);

    /* Long contact bounce, and short pulses: the lower limit moves between them. */
    run(&c, &(dial_t){ .brk = 34, .make = 60, .bounce = 14 }, -1, -1);
    pulse_test_analyze(&c, &std, &r);
    CHECK(r.verdict == PULSE_VERDICT_TUNED && r.bounce_max == 14 && r.recommended.min_ms == 24);
    CHECK(r.recommended.max_ms == 120);
    for (int s = 0; s < PULSE_TEST_STEPS; s++) CHECK(r.steps[s].good);

    /* Slow makes: the end-of-digit pause grows. */
    run(&c, &(dial_t){ .brk = 100, .make = 170 }, -1, -1);
    pulse_test_analyze(&c, &std, &r);
    CHECK(r.verdict == PULSE_VERDICT_TUNED && r.recommended.gap_ms == 450 && r.recommended.max_ms == 130);

    /* Too slow for any setting. */
    run(&c, &(dial_t){ .brk = 240, .make = 120 }, -1, -1);
    pulse_test_analyze(&c, &std, &r);
    CHECK(r.verdict == PULSE_VERDICT_SLOW && r.recommended.max_ms == PULSE_MAX_HI);

    /* One digit misdialed and one skipped: still enough to measure, and both are marked. */
    run(&c, &(dial_t){ .brk = 128, .make = 66 }, 1, 4);
    pulse_test_analyze(&c, &std, &r);
    CHECK(r.verdict == PULSE_VERDICT_TUNED && r.good_steps == 4);
    CHECK(!r.steps[1].good && r.steps[1].breaks == 5 && !r.steps[4].good && r.steps[4].breaks == 0);

    /* Three misdialed: not enough, and nothing is recommended. */
    run(&c, &(dial_t){ .brk = 128, .make = 66 }, 0, 1);
    c.n[2] = 0; c.n[3] = 0;
    pulse_test_analyze(&c, &std, &r);
    CHECK(r.verdict == PULSE_VERDICT_UNCLEAR && memcmp(&r.recommended, &std, sizeof(std)) == 0);

    /* Nothing dialed at all. */
    pulse_test_init(&c);
    pulse_test_analyze(&c, &std, &r);
    CHECK(r.verdict == PULSE_VERDICT_UNCLEAR && r.good_steps == 0 && r.break_min == 0 && r.pps10 == 0);

    /* More breaks than fit: that digit is set aside, not misread. */
    pulse_test_init(&c);
    for (int i = 0; i < PULSE_TEST_EDGES + 3; i++) {
        pulse_test_on_level(&c, 0, 40, 100);
        pulse_test_on_level(&c, 1, 60, 160);
    }
    CHECK(c.n[0] == PULSE_TEST_EDGES && c.dropped[0] == 3);
    pulse_test_analyze(&c, &std, &r);
    CHECK(!r.steps[0].good);

    CHECK(!pulse_timing_valid(&(pulse_timing_t){ 15, 300, 300 }));
    CHECK(!pulse_timing_valid(&(pulse_timing_t){ 2, 120, 300 }));
    CHECK(pulse_timing_valid(&std));

    printf("test_pulse_test: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
