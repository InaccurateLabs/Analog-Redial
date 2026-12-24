/* Host test for the speaking clock's tones and wording (components/timeclock/clk_sched.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "clk_sched.h"

#define SR 48000
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* 2027-03-04 05:17:00 UTC: hour 5, minute 17 (odd: a 600 Hz minute). */
static const int64_t T0 = 1804915020LL;
static int64_t minute_start(int h, int m) { return (T0 / 86400) * 86400 + h * 3600 + m * 60; }

static int peak(const int16_t *b, size_t from, size_t to)
{
    int pk = 0;
    for (size_t i = from; i < to; i++) { int v = abs(b[i]); if (v > pk) pk = v; }
    return pk;
}

/* Frequency from the zero crossings (both ways) over [from, to). */
static double freq(const int16_t *b, size_t from, size_t to)
{
    int c = 0;
    for (size_t i = from + 1; i < to; i++) if ((b[i - 1] < 0) != (b[i] < 0)) c++;
    return c / 2.0 / ((double)(to - from) / SR);
}

static int16_t *render_minute(clk_style_t st, int64_t start_s, size_t secs)
{
    size_t n = secs * SR;
    int16_t *b = calloc(n, sizeof(int16_t));
    clk_render(st, start_s * 1000000LL, SR, b, n);
    return b;
}

static void test_table(void)
{
    CHECK(clk_bg_tone_hz(5, 1) == 600, "min 1");
    CHECK(clk_bg_tone_hz(5, 2) == 440, "min 2 is 440 Hz");
    CHECK(clk_bg_tone_hz(0, 2) == 500, "min 2 of hour 0 is 500 Hz");
    CHECK(clk_bg_tone_hz(5, 3) == 600 && clk_bg_tone_hz(5, 4) == 500, "alternate");
    CHECK(clk_bg_tone_hz(5, 0) == 0 && clk_bg_tone_hz(5, 29) == 0 && clk_bg_tone_hz(5, 30) == 0, "quiet minutes");
    CHECK(clk_bg_tone_hz(5, 43) == 0 && clk_bg_tone_hz(5, 52) == 0 && clk_bg_tone_hz(5, 53) == 600, "43-52 quiet, 53 back");
    CHECK(clk_bg_tone_hz(5, 59) == 0 && clk_bg_tone_hz(5, 60) == 0, "59 and out of range");
}

static void test_wwv_minute(int h, int m, int want_bg, int want_beep)
{
    int16_t *b = render_minute(CLK_STYLE_WWV, minute_start(h, m), 60);
    /* the minute beep: 800 ms, then nothing until the tone starts at second 1 + 30 ms */
    double f = freq(b, 2400, 36000);
    CHECK(f > want_beep - 15 && f < want_beep + 15, "%02d:%02d beep is %.0f Hz, want %d", h, m, f, want_beep);
    CHECK(peak(b, 100, 38300) > 5000, "beep level %d", peak(b, 100, 38300));
    CHECK(peak(b, 38500, SR - 20) == 0, "silence after the beep");
    for (int s = 1; s < 60; s++) {
        size_t o = (size_t)s * SR;
        if (s != 29 && s != 59) {
            CHECK(peak(b, o + 24, o + 235) > 6000, "%02d:%02d s%d tick missing (%d)", h, m, s, peak(b, o + 24, o + 235));
            double tf = freq(b, o + 2, o + 238);
            CHECK(tf > 880 && tf < 1120, "s%d tick is %.0f Hz", s, tf);
            CHECK(peak(b, o + 245, o + 1430) == 0,
                  "s%d: not quiet in the 25 ms after the tick (%d)", s, peak(b, o + 245, o + 1430));
        } else if (s == 59) {
            CHECK(peak(b, o, o + SR) == 0, "s59 should be silent, peak %d", peak(b, o, o + SR));
        }
        if (want_bg && s <= 44) {
            size_t a = o + 1500, z = o + 47400;
            if (s == 29) { a = o + 100; z = o + 47400; }
            CHECK(peak(b, a, z) > 1500, "s%d: no background tone", s);
            double bf = freq(b, a + 100, z - 100);
            CHECK(bf > want_bg - 10 && bf < want_bg + 10, "s%d background %.1f Hz, want %d", s, bf, want_bg);
            CHECK(peak(b, o + 47560, o + SR) == 0 || s == 28, "s%d: tone runs into the next tick's gap", s);
        } else if (s >= 45 && s != 59) {
            CHECK(peak(b, o + 245, o + SR) == 0, "s%d: tone after second 44 (%d)", s, peak(b, o + 245, o + SR));
        }
    }
    /* 28 and 29 are one tone, with no gap or tick at 29 */
    if (want_bg) {
        size_t o29 = 29 * (size_t)SR;
        CHECK(peak(b, o29 - 200, o29 + 200) > 1500, "tone should run through 29.0");
        int quiet = 1;
        for (size_t i = o29 - 100; i < o29 + 100; i++) if (b[i] != 0) quiet = 0;
        CHECK(!quiet, "gap at 29");
    }
    free(b);
}

static void test_frames_match(void)
{
    int64_t t0 = minute_start(5, 17) * 1000000LL + 55000000LL;   /* 5 s before the minute ends */
    size_t n = 10 * SR;
    int16_t *all = calloc(n, 2), *fr = calloc(n, 2);
    clk_render(CLK_STYLE_WWV, t0, SR, all, n);
    for (size_t k = 0; k < n / 480; k++)
        clk_render(CLK_STYLE_WWV, t0 + (int64_t)k * 10000, SR, fr + k * 480, 480);
    CHECK(!memcmp(all, fr, n * 2), "10 ms frames differ from one long render");
    /* a start that isn't on the sample grid still lines up: shifting by half a sample moves nothing a lot */
    int16_t *a = calloc(2000, 2), *c = calloc(2000, 2);
    clk_render(CLK_STYLE_WWV, minute_start(5, 17) * 1000000LL + 3 * 1000000LL - 1000, SR, a, 2000);
    clk_render(CLK_STYLE_WWV, minute_start(5, 17) * 1000000LL + 3 * 1000000LL - 1000 + 5, SR, c, 2000);
    CHECK(peak(a, 0, 2000) > 6000 && peak(c, 0, 2000) > 6000, "tick found across a frame start");
    free(all); free(fr); free(a); free(c);
}

static void test_phone(void)
{
    int16_t *b = render_minute(CLK_STYLE_PHONE, minute_start(5, 17), 60);
    for (int s = 0; s < 60; s++) {
        size_t o = (size_t)s * SR;
        if (s % 20 == 0) {
            CHECK(peak(b, o + 100, o + 23800) > 4000, "s%d: no beep", s);
            double f = freq(b, o + 2400, o + 21600);
            CHECK(f > 985 && f < 1015, "s%d beep %.0f Hz", s, f);
            CHECK(peak(b, o + 24100, o + SR) == 0, "s%d: sound after a 0.5 s beep", s);
        } else {
            /* a soft 4 ms tick, then silence */
            int pk = peak(b, o, o + 250);
            CHECK(pk > 800 && pk < 3200, "s%d: soft tick level %d", s, pk);
            CHECK(peak(b, o + 300, o + SR) == 0, "s%d: sound after the soft tick (%d)", s, peak(b, o + 300, o + SR));
        }
    }
    free(b);
    /* the ticks stop where the voice starts */
    int16_t *c = calloc((size_t)SR, 2);
    int64_t t0 = (minute_start(5, 17) + 6) * 1000000LL;
    clk_render_ticks(CLK_STYLE_PHONE, t0, SR, c, SR, (minute_start(5, 17) + 6) * 1000000LL);
    CHECK(peak(c, 0, SR) == 0, "no soft tick at or after the voice's start");
    clk_render_ticks(CLK_STYLE_PHONE, t0, SR, c, SR, (minute_start(5, 17) + 7) * 1000000LL);
    CHECK(peak(c, 0, 250) > 800, "soft tick before the voice's start");
    free(c);
}

static void test_marks(void)
{
    int64_t t = minute_start(5, 17) * 1000000LL;
    CHECK(clk_next_mark_s(CLK_STYLE_WWV, t + 30500000) == minute_start(5, 18), "next minute");
    CHECK(clk_next_mark_s(CLK_STYLE_WWV, t) == minute_start(5, 18), "on a mark: the next one");
    CHECK(clk_next_mark_s(CLK_STYLE_PHONE, t + 34200000) == minute_start(5, 17) + 40, "next 20 s");
    CHECK(clk_next_mark_s(CLK_STYLE_PHONE, t + 59999999) == minute_start(5, 18), "20 s mark at the minute");
}

static void names(const clk_plan_t *p, char *out, size_t len)
{
    out[0] = 0;
    for (int i = 0; i < p->n; i++) {
        char t[16];
        strncat(out, i ? " " : "", len - strlen(out) - 1);
        strncat(out, clk_clip_name(p->item[i].clip, t, sizeof(t)), len - strlen(out) - 1);
    }
}

static void check_plan(const char *what, clk_style_t st, int h, int m, int s, clk_zone_t z, bool dst, bool shortf,
                       const char *want)
{
    clk_plan_t p;
    char got[200];
    clk_build_plan(&p, st, h, m, s, z, dst, shortf);
    names(&p, got, sizeof(got));
    CHECK(!strcmp(got, want), "%s:\n   got  %s\n   want %s", what, got, want);
}

static void test_plans(void)
{
    check_plan("WWV pacific", CLK_STYLE_WWV, 11, 13, 0, CLK_ZONE_PACIFIC, false,  false,
               "clk_at_tone n11 clk_hours n13 clk_minutes clk_pacific clk_standard clk_time");
    check_plan("WWV singular", CLK_STYLE_WWV, 1, 1, 0, CLK_ZONE_UTC, false, false,
               "clk_at_tone n1 clk_hour n1 clk_minute clk_utc");
    check_plan("WWV midnight", CLK_STYLE_WWV, 0, 0, 0, CLK_ZONE_EASTERN, true, false,
               "clk_at_tone n0 clk_hours n0 clk_minutes clk_eastern clk_daylight clk_time");
    check_plan("phone with seconds", CLK_STYLE_PHONE, 11, 13, 40, CLK_ZONE_PACIFIC, true, false,
               "clk_at_tone clk_will_be n11 clk_hours n13 clk_minutes and n40 clk_seconds clk_pacific clk_daylight clk_time");
    check_plan("phone exactly", CLK_STYLE_PHONE, 23, 59, 0, CLK_ZONE_LOCAL, false, false,
               "clk_at_tone clk_will_be n23 clk_hours n59 clk_minutes clk_exactly clk_local clk_time");
    check_plan("phone short", CLK_STYLE_PHONE, 11, 13, 10, CLK_ZONE_PACIFIC, false, true,
               "clk_at_tone n11 clk_hours n13 clk_minutes and n10 clk_seconds clk_pacific clk_standard clk_time");
    check_plan("phone 1 minute 1 second", CLK_STYLE_PHONE, 1, 1, 1, CLK_ZONE_UTC, false, false,
               "clk_at_tone clk_will_be n1 clk_hour n1 clk_minute and n1 clk_second clk_utc");
    /* the longest plan fits */
    clk_plan_t p;
    clk_build_plan(&p, CLK_STYLE_PHONE, 23, 59, 59, CLK_ZONE_HAWAII, false, false);
    CHECK(p.n <= CLK_PLAN_MAX && p.n == 12, "longest plan is %d items", p.n);
}

static void test_choose_form(void)
{
    const int64_t M = 600LL * 1000000, LEAD = 150000;
    int64_t st = 0;
    /* telephone clock, 20 s cycle, voice ends 1.5 s before the beep: a sentence 8.341 s long starts 9.991 s before it */
    CHECK(clk_choose_form(CLK_STYLE_PHONE, M, M - 19990000, LEAD, 8341, 7435, &st) == CLK_FORM_FULL && st == M - 9991000,
          "phone full, start %lld", (long long)(st - M));
    /* a sentence so long it would start inside the last beep says the short form */
    CHECK(clk_choose_form(CLK_STYLE_PHONE, M, M - 19990000, LEAD, 18500, 17000, &st) == CLK_FORM_SHORT && st == M - 18650000,
          "phone long sentence goes short, start %lld", (long long)(st - M));
    /* picked up part-way: short if it still fits, else wait for the next beep */
    CHECK(clk_choose_form(CLK_STYLE_PHONE, M, M - 8800000, LEAD, 8341, 7435, &st) == CLK_FORM_SHORT && st == M - 8800000,
          "joined 2.2 s in: short form, now");
    CHECK(clk_choose_form(CLK_STYLE_PHONE, M, M - 7000000, LEAD, 8341, 7435, &st) == CLK_FORM_NONE, "joined late: none");
    /* a little late (under 0.4 s): started at once */
    CHECK(clk_choose_form(CLK_STYLE_PHONE, M, M - 9700000, LEAD, 8341, 7435, &st) == CLK_FORM_FULL && st == M - 9700000,
          "slightly late starts now");
    /* WWV: one form, in the last seconds of the minute */
    CHECK(clk_choose_form(CLK_STYLE_WWV, M, M - 12000000, LEAD, 6300, 3000, &st) == CLK_FORM_FULL && st == M - 7950000,
          "WWV start %lld", (long long)(st - M));
    CHECK(clk_choose_form(CLK_STYLE_WWV, M, M - 7700000, LEAD, 6300, 3000, &st) == CLK_FORM_FULL && st == M - 7700000, "WWV a bit late");
    CHECK(clk_choose_form(CLK_STYLE_WWV, M, M - 6400000, LEAD, 6300, 3000, &st) == CLK_FORM_NONE, "WWV too late: no short form");
    CHECK(clk_choose_form(CLK_STYLE_WWV, M, M - 12000000, LEAD, 15000, -1, &st) == CLK_FORM_NONE, "WWV never starts before :46");
    CHECK(clk_choose_form(CLK_STYLE_PHONE, M, M - 9000000, LEAD, -1, -1, &st) == CLK_FORM_NONE, "no clips: none");
}

static void test_zones(void)
{
    bool dst;
    CHECK(clk_zone_from_abbrev("PST", &dst) == CLK_ZONE_PACIFIC && !dst, "PST");
    CHECK(clk_zone_from_abbrev("PDT", &dst) == CLK_ZONE_PACIFIC && dst, "PDT");
    CHECK(clk_zone_from_abbrev("AKDT", &dst) == CLK_ZONE_ALASKA && dst, "AKDT");
    CHECK(clk_zone_from_abbrev("HST", &dst) == CLK_ZONE_HAWAII && !dst, "HST");
    CHECK(clk_zone_from_abbrev("UTC", &dst) == CLK_ZONE_UTC && !dst, "UTC");
    CHECK(clk_zone_from_abbrev("GMT", &dst) == CLK_ZONE_UTC, "GMT");
    CHECK(clk_zone_from_abbrev("CET", &dst) == CLK_ZONE_LOCAL && !dst, "CET has no clips");
    CHECK(clk_zone_from_abbrev(NULL, &dst) == CLK_ZONE_LOCAL, "NULL");
    char t[16];
    CHECK(!strcmp(clk_clip_name(59, t, sizeof(t)), "n59") && !strcmp(clk_clip_name(CLK_W_AND, t, sizeof(t)), "and"), "names");
}

int main(void)
{
    test_table();
    test_wwv_minute(5, 17, 600, 1000);   /* an ordinary odd minute */
    test_wwv_minute(5, 18, 500, 1000);   /* even: 500 Hz */
    test_wwv_minute(5, 2, 440, 1000);    /* the 440 Hz minute */
    test_wwv_minute(5, 0, 0, 1500);      /* the hour: 1500 Hz beep, no tone */
    test_wwv_minute(5, 45, 0, 1000);     /* a quiet minute: ticks only */
    test_frames_match();
    test_phone();
    test_marks();
    test_plans();
    test_choose_form();
    test_zones();
    if (fails) { printf("test_clk_sched: %d FAILED\n", fails); return 1; }
    printf("test_clk_sched: ok\n");
    return 0;
}
