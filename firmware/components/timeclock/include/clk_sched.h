/*
 * clk_sched.h -- the speaking clock's tones and wording, with no ESP-IDF in it (host-tested:
 * firmware/test/host/test_clk_sched.c). timeclock.h puts it on a phone line.
 *
 * Two styles, both timed to the wall clock:
 *
 *   WWV     The US time station's audio, as NIST specifies it and as kalafut/wwv (MIT) renders it: a 5 ms
 *           1000 Hz tick each second (none at 29 and 59), an 800 ms beep to start each minute (1500 Hz at
 *           the top of the hour), a 500 or 600 Hz tone (440 Hz in minute 2) through seconds 1-44 by the
 *           station's minute table, and a 40 ms gap around each tick. Late in the minute a voice says
 *           "At the tone, 11 hours, 13 minutes, Pacific Standard Time"; the tone is the minute's beep.
 *
 *   PHONE   The old telephone time-of-day clock: every 10 seconds a voice says "At the tone, the time
 *           will be 11 hours, 13 minutes and 40 seconds, Pacific Standard Time", and a 0.5 s beep marks it.
 *
 * Time is UTC microseconds for the tones, and the local time for the words.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { CLK_STYLE_WWV = 0, CLK_STYLE_PHONE = 1 } clk_style_t;

/* Levels, of full scale. A single pure tone sounds louder than a mix, so these are low: the dial tone's
 * two tones are 0.3 each. */
#define CLK_AMP_TICK 0.30f
#define CLK_AMP_BEEP 0.25f
#define CLK_AMP_TONE 0.12f
/* The telephone clock's tick on the seconds between its beep and the voice: quiet and short. */
#define CLK_AMP_SOFT_TICK 0.08f

/* The seconds between beeps, and how long before one the voice should be over. */
#define CLK_PERIOD_S(style)  ((style) == CLK_STYLE_PHONE ? 20 : 60)
#define CLK_VOICE_END_MARGIN_MS 1500
/* The earliest a sentence may start, in ms after the previous beep: after the telephone clock's 0.5 s beep, and
 * after the WWV tones end (second 45; the voice is then 14 s from the next beep at most). */
#define CLK_VOICE_EARLIEST_MS(style) ((style) == CLK_STYLE_PHONE ? 700 : 46000)
/* A sentence that would start more than this late is left for the next beep. */
#define CLK_LATE_MS 400

/* The background tone of a UTC minute, in Hz: 0 none, else 440, 500 or 600. */
int clk_bg_tone_hz(int utc_hour, int utc_minute);

/* Adds the style's ticks, beeps and tones to buf: n mono samples at sr Hz, the first one playing at
 * t_us (UTC microseconds since 1970). Clips instead of wrapping. No state: any frame can be made alone. */
void clk_render(clk_style_t style, int64_t t_us, uint32_t sr, int16_t *buf, size_t n);
/* Same, and the telephone clock's soft ticks stop at tick_end_us (where the voice begins). */
void clk_render_ticks(clk_style_t style, int64_t t_us, uint32_t sr, int16_t *buf, size_t n, int64_t tick_end_us);

/* The next beep after t_us, in whole UTC seconds since 1970. */
int64_t clk_next_mark_s(clk_style_t style, int64_t t_us);

/* ---- the words ---- */

typedef enum {
    CLK_ZONE_LOCAL = 0,   /* "local time": a zone with no clips */
    CLK_ZONE_UTC,
    CLK_ZONE_PACIFIC, CLK_ZONE_MOUNTAIN, CLK_ZONE_CENTRAL, CLK_ZONE_EASTERN, CLK_ZONE_ALASKA, CLK_ZONE_HAWAII,
} clk_zone_t;

/* A zone from its abbreviation ("PST", "PDT", "UTC", ...); *dst says whether it names daylight time. */
clk_zone_t clk_zone_from_abbrev(const char *abbr, bool *dst);

/* A clip is a number 0-59 ("n0".."n59" in the voice pack) or one of these words. */
enum {
    CLK_W_AT_TONE = 100, CLK_W_WILL_BE, CLK_W_HOUR, CLK_W_HOURS, CLK_W_MINUTE, CLK_W_MINUTES,
    CLK_W_SECOND, CLK_W_SECONDS, CLK_W_AND, CLK_W_EXACTLY, CLK_W_UTC, CLK_W_LOCAL, CLK_W_TIME,
    CLK_W_STANDARD, CLK_W_DAYLIGHT, CLK_W_PACIFIC, CLK_W_MOUNTAIN, CLK_W_CENTRAL, CLK_W_EASTERN,
    CLK_W_ALASKA, CLK_W_HAWAII,
    CLK_W_END
};
#define CLK_WORDS (CLK_W_END - CLK_W_AT_TONE)

typedef struct {
    uint8_t  clip;      /* 0-59, or CLK_W_* */
    uint16_t gap_ms;    /* silence after it */
} clk_item_t;

#define CLK_PLAN_MAX 16
typedef struct {
    clk_item_t item[CLK_PLAN_MAX];
    int        n;
} clk_plan_t;

/* The announcement of the time at the next beep (hour 0-23, minute, second in the zone's local time).
 * short_form drops "the time will be" for a voice that would run into the next beep. */
void clk_build_plan(clk_plan_t *p, clk_style_t style, int hour, int minute, int second,
                    clk_zone_t zone, bool dst, bool short_form);

typedef enum { CLK_FORM_NONE = 0, CLK_FORM_FULL, CLK_FORM_SHORT } clk_form_t;

/* Which form of the sentence to say for the beep at mark_us (UTC us), and when to start it, given the two
 * forms' lengths in ms (short_ms < 0: no short form) and `lead_us`, how long the player takes to put sound
 * out. The sentence must end CLK_VOICE_END_MARGIN_MS before the beep, not start before the previous beep or
 * the tones are over, and not more than CLK_LATE_MS after `now_us` (a sentence started late says what's
 * planned and ends nearer the beep: the telephone clock, picked up part-way, uses the short form). */
clk_form_t clk_choose_form(clk_style_t style, int64_t mark_us, int64_t now_us, int64_t lead_us,
                           int full_ms, int short_ms, int64_t *start_us);

/* The voice pack's name for a clip: "n12", "clk_hours", "and"... (buf at least 12 bytes). */
const char *clk_clip_name(uint8_t clip, char *buf, size_t len);

#ifdef __cplusplus
}
#endif
