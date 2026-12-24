/* clk_sched.c -- see clk_sched.h. */
#include "clk_sched.h"
#include <stdio.h>
#include <string.h>

/* One quarter-turn is enough in principle; the full circle plus one entry keeps the interpolation simple. */
static const int16_t SINE[257] = {
    0, 804, 1608, 2410, 3212, 4011, 4808, 5602, 6393, 7179, 7962, 8739,
    9512, 10278, 11039, 11793, 12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594, 23170, 23731, 24279, 24811,
    25329, 25832, 26319, 26790, 27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971, 32137, 32285, 32412, 32521,
    32609, 32678, 32728, 32757, 32767, 32757, 32728, 32678, 32609, 32521, 32412, 32285,
    32137, 31971, 31785, 31580, 31356, 31113, 30852, 30571, 30273, 29956, 29621, 29268,
    28898, 28510, 28105, 27683, 27245, 26790, 26319, 25832, 25329, 24811, 24279, 23731,
    23170, 22594, 22005, 21403, 20787, 20159, 19519, 18868, 18204, 17530, 16846, 16151,
    15446, 14732, 14010, 13279, 12539, 11793, 11039, 10278, 9512, 8739, 7962, 7179,
    6393, 5602, 4808, 4011, 3212, 2410, 1608, 804, 0, -804, -1608, -2410,
    -3212, -4011, -4808, -5602, -6393, -7179, -7962, -8739, -9512, -10278, -11039, -11793,
    -12539, -13279, -14010, -14732, -15446, -16151, -16846, -17530, -18204, -18868, -19519, -20159,
    -20787, -21403, -22005, -22594, -23170, -23731, -24279, -24811, -25329, -25832, -26319, -26790,
    -27245, -27683, -28105, -28510, -28898, -29268, -29621, -29956, -30273, -30571, -30852, -31113,
    -31356, -31580, -31785, -31971, -32137, -32285, -32412, -32521, -32609, -32678, -32728, -32757,
    -32767, -32757, -32728, -32678, -32609, -32521, -32412, -32285, -32137, -31971, -31785, -31580,
    -31356, -31113, -30852, -30571, -30273, -29956, -29621, -29268, -28898, -28510, -28105, -27683,
    -27245, -26790, -26319, -25832, -25329, -24811, -24279, -23731, -23170, -22594, -22005, -21403,
    -20787, -20159, -19519, -18868, -18204, -17530, -16846, -16151, -15446, -14732, -14010, -13279,
    -12539, -11793, -11039, -10278, -9512, -8739, -7962, -7179, -6393, -5602, -4808, -4011,
    -3212, -2410, -1608, -804, 0,
};

static int32_t sine_q15(uint32_t phase)
{
    uint32_t i = phase >> 24;
    int32_t frac = (int32_t)((phase >> 8) & 0xFFFF);
    int32_t a = SINE[i], b = SINE[i + 1];
    return a + (((b - a) * frac) >> 16);
}

/* WWV's minute table (NIST Special Publication 432, the column for Fort Collins): 0 none, 4 = 440 Hz,
 * 5 = 500 Hz, 6 = 600 Hz. Minutes 0 and 30 carry the station announcement, 29 and 43-52 are quiet. */
static const uint8_t BG[60] = {
    0, 6, 4, 6, 5, 6, 5, 6, 5, 6,    /* 0-9 */
    5, 6, 5, 6, 5, 6, 5, 6, 5, 6,    /* 10-19 */
    5, 6, 5, 6, 5, 6, 5, 6, 5, 0,    /* 20-29 */
    0, 6, 5, 6, 5, 6, 5, 6, 5, 6,    /* 30-39 */
    5, 6, 5, 0, 0, 0, 0, 0, 0, 0,    /* 40-49 */
    0, 0, 0, 6, 5, 6, 5, 6, 5, 0,    /* 50-59 */
};

int clk_bg_tone_hz(int utc_hour, int utc_minute)
{
    if (utc_minute < 0 || utc_minute > 59) return 0;
    int code = BG[utc_minute];
    /* The 440 Hz tone is not sent in the day's first hour: that minute carries 500 Hz instead. */
    if (utc_hour == 0 && utc_minute == 2) code = BG[4];
    return code == 4 ? 440 : code * 100;
}

/* What the sample at (second of minute, sample of the second) is: Hz (0 = nothing), how far into the burst
 * it is, and how many samples of it remain. */
#define Q15(a) ((int32_t)((a) * 32768.0f))

typedef struct {
    int      hz;
    int32_t  amp;       /* Q15 */
    uint32_t idx, rem, fade;
} voice_t;

static void classify(voice_t *v, clk_style_t style, int sec, int minute, int bg_hz, uint32_t p, uint32_t sr, bool soft_tick)
{
    v->hz = 0;
    if (style == CLK_STYLE_PHONE) {
        uint32_t beep = sr / 2;   /* 0.5 s */
        if (sec % CLK_PERIOD_S(CLK_STYLE_PHONE) == 0 && p < beep) {
            v->hz = 1000; v->amp = Q15(CLK_AMP_BEEP); v->idx = p; v->rem = beep - p; v->fade = sr / 1000;
        } else if (soft_tick && sec % CLK_PERIOD_S(CLK_STYLE_PHONE) != 0 && p < sr * 4 / 1000) {
            v->hz = 1000; v->amp = Q15(CLK_AMP_SOFT_TICK); v->idx = p; v->rem = sr * 4 / 1000 - p; v->fade = sr / 2000;
        }
        return;
    }
    uint32_t tick = sr * 5 / 1000, on = sr * 30 / 1000, off = sr * 990 / 1000, beep = sr * 800 / 1000;
    if (sec == 0) {
        if (p < beep) {
            v->hz = minute == 0 ? 1500 : 1000;
            v->amp = Q15(CLK_AMP_BEEP); v->idx = p; v->rem = beep - p; v->fade = sr / 1000;
        }
        return;
    }
    if (sec != 29 && sec != 59 && p < tick) {
        v->hz = 1000; v->amp = Q15(CLK_AMP_TICK); v->idx = p; v->rem = tick - p; v->fade = sr / 2000;
        return;
    }
    if (bg_hz && sec <= 44) {
        /* 28 and 29 are one tone: the tick at 29 is left out and the gap with it. */
        if (sec == 28) {
            if (p >= on) { v->idx = p - on; v->rem = (sr - p) + off; v->hz = bg_hz; }
        } else if (sec == 29) {
            if (p < off) { v->idx = (sr - on) + p; v->rem = off - p; v->hz = bg_hz; }
        } else if (p >= on && p < off) {
            v->idx = p - on; v->rem = off - p; v->hz = bg_hz;
        }
        if (v->hz) { v->amp = Q15(CLK_AMP_TONE); v->fade = sr / 1000; }
    }
}

void clk_render(clk_style_t style, int64_t t_us, uint32_t sr, int16_t *buf, size_t n)
{
    clk_render_ticks(style, t_us, sr, buf, n, INT64_MAX);
}

void clk_render_ticks(clk_style_t style, int64_t t_us, uint32_t sr, int16_t *buf, size_t n, int64_t tick_end_us)
{
    if (!buf || !n || !sr || t_us < 0) return;
    int64_t es = t_us / 1000000;
    uint32_t p = (uint32_t)((uint64_t)(t_us - es * 1000000) * sr / 1000000);
    int sec = (int)(es % 60), minute = (int)((es / 60) % 60), hour = (int)((es / 3600) % 24);
    int bg_hz = clk_bg_tone_hz(hour, minute);
    int cur_hz = 0;
    uint32_t inc = 0;

    for (size_t i = 0; i < n; i++, p++) {
        if (p >= sr) {
            p -= sr;
            es++;
            if (++sec == 60) {
                sec = 0;
                minute = (int)((es / 60) % 60);
                hour = (int)((es / 3600) % 24);
                bg_hz = clk_bg_tone_hz(hour, minute);
            }
        }
        voice_t v;
        classify(&v, style, sec, minute, bg_hz, p, sr, es * 1000000 < tick_end_us);
        if (!v.hz) continue;
        if (v.hz != cur_hz) {
            cur_hz = v.hz;
            inc = (uint32_t)(((uint64_t)(uint32_t)v.hz << 32) / sr);
        }
        int32_t s = sine_q15(v.idx * inc);
        /* A short ramp at each end, so a burst that ends mid-wave doesn't click. */
        uint32_t edge = v.idx < v.rem ? v.idx : v.rem;
        if (v.fade && edge < v.fade) s = s * (int32_t)edge / (int32_t)v.fade;
        s = (s * v.amp) >> 15;
        int32_t o = buf[i] + s;
        buf[i] = (int16_t)(o > 32767 ? 32767 : o < -32768 ? -32768 : o);
    }
}

int64_t clk_next_mark_s(clk_style_t style, int64_t t_us)
{
    int64_t period = CLK_PERIOD_S(style);
    int64_t s = t_us / 1000000;
    return (s / period + 1) * period;
}

/* ---- the words ---- */

clk_zone_t clk_zone_from_abbrev(const char *abbr, bool *dst)
{
    static const struct { const char *abbr; clk_zone_t zone; bool dst; } Z[] = {
        { "PST", CLK_ZONE_PACIFIC, false }, { "PDT", CLK_ZONE_PACIFIC, true },
        { "MST", CLK_ZONE_MOUNTAIN, false }, { "MDT", CLK_ZONE_MOUNTAIN, true },
        { "CST", CLK_ZONE_CENTRAL, false }, { "CDT", CLK_ZONE_CENTRAL, true },
        { "EST", CLK_ZONE_EASTERN, false }, { "EDT", CLK_ZONE_EASTERN, true },
        { "AKST", CLK_ZONE_ALASKA, false }, { "AKDT", CLK_ZONE_ALASKA, true },
        { "HST", CLK_ZONE_HAWAII, false },
        { "UTC", CLK_ZONE_UTC, false }, { "GMT", CLK_ZONE_UTC, false }, { "UCT", CLK_ZONE_UTC, false },
    };
    if (dst) *dst = false;
    if (!abbr) return CLK_ZONE_LOCAL;
    for (size_t i = 0; i < sizeof(Z) / sizeof(Z[0]); i++) {
        if (!strcmp(abbr, Z[i].abbr)) {
            if (dst) *dst = Z[i].dst;
            return Z[i].zone;
        }
    }
    return CLK_ZONE_LOCAL;
}

static void add(clk_plan_t *p, uint8_t clip, uint16_t gap)
{
    if (p->n < CLK_PLAN_MAX) p->item[p->n++] = (clk_item_t){ clip, gap };
}

static void add_zone(clk_plan_t *p, clk_zone_t zone, bool dst)
{
    static const uint8_t NAME[] = { 0, 0, CLK_W_PACIFIC, CLK_W_MOUNTAIN, CLK_W_CENTRAL, CLK_W_EASTERN,
                                    CLK_W_ALASKA, CLK_W_HAWAII };
    if (zone == CLK_ZONE_UTC) { add(p, CLK_W_UTC, 0); return; }
    if (zone == CLK_ZONE_LOCAL) {
        add(p, CLK_W_LOCAL, 40);
    } else {
        add(p, NAME[zone], 40);
        add(p, dst ? CLK_W_DAYLIGHT : CLK_W_STANDARD, 40);
    }
    add(p, CLK_W_TIME, 0);
}

void clk_build_plan(clk_plan_t *p, clk_style_t style, int hour, int minute, int second,
                    clk_zone_t zone, bool dst, bool short_form)
{
    p->n = 0;
    if (hour < 0 || hour > 23) hour = 0;
    if (minute < 0 || minute > 59) minute = 0;
    if (second < 0 || second > 59) second = 0;
    if (style == CLK_STYLE_WWV) {
        add(p, CLK_W_AT_TONE, 250);
        add(p, (uint8_t)hour, 100);
        add(p, hour == 1 ? CLK_W_HOUR : CLK_W_HOURS, 400);
        add(p, (uint8_t)minute, 100);
        add(p, minute == 1 ? CLK_W_MINUTE : CLK_W_MINUTES, 400);
    } else {
        /* Tighter than WWV's pauses: the whole sentence has to fit between two beeps 10 s apart. */
        add(p, CLK_W_AT_TONE, short_form ? 200 : 80);
        if (!short_form) add(p, CLK_W_WILL_BE, 100);
        add(p, (uint8_t)hour, 50);
        add(p, hour == 1 ? CLK_W_HOUR : CLK_W_HOURS, 150);
        add(p, (uint8_t)minute, 50);
        if (second == 0) {
            add(p, minute == 1 ? CLK_W_MINUTE : CLK_W_MINUTES, 120);
            add(p, CLK_W_EXACTLY, 250);
        } else {
            add(p, minute == 1 ? CLK_W_MINUTE : CLK_W_MINUTES, 100);
            add(p, CLK_W_AND, 50);
            add(p, (uint8_t)second, 50);
            add(p, second == 1 ? CLK_W_SECOND : CLK_W_SECONDS, 200);
        }
    }
    add_zone(p, zone, dst);
}

const char *clk_clip_name(uint8_t clip, char *buf, size_t len)
{
    static const char *const W[CLK_WORDS] = {
        "clk_at_tone", "clk_will_be", "clk_hour", "clk_hours", "clk_minute", "clk_minutes",
        "clk_second", "clk_seconds", "and", "clk_exactly", "clk_utc", "clk_local", "clk_time",
        "clk_standard", "clk_daylight", "clk_pacific", "clk_mountain", "clk_central", "clk_eastern",
        "clk_alaska", "clk_hawaii",
    };
    if (clip >= CLK_W_AT_TONE && clip < CLK_W_END) return W[clip - CLK_W_AT_TONE];
    snprintf(buf, len, "n%u", clip);
    return buf;
}

clk_form_t clk_choose_form(clk_style_t style, int64_t mark_us, int64_t now_us, int64_t lead_us,
                           int full_ms, int short_ms, int64_t *start_us)
{
    int64_t earliest = mark_us - (int64_t)CLK_PERIOD_S(style) * 1000000 + (int64_t)CLK_VOICE_EARLIEST_MS(style) * 1000;
    for (int f = 0; f < 2; f++) {
        int ms = f == 0 ? full_ms : (style == CLK_STYLE_PHONE ? short_ms : -1);
        if (ms < 0) continue;
        int64_t start = mark_us - (int64_t)(CLK_VOICE_END_MARGIN_MS + ms) * 1000 - lead_us;
        if (start < earliest) continue;
        if (start < now_us - (int64_t)CLK_LATE_MS * 1000) continue;
        *start_us = start < now_us ? now_us : start;
        return f == 0 ? CLK_FORM_FULL : CLK_FORM_SHORT;
    }
    return CLK_FORM_NONE;
}
