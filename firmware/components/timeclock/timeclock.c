/* timeclock.c -- see timeclock.h. */
#include "timeclock.h"

#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "audio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "player.h"
#include "weather.h"

static const char *TAG = "timeclock";

/* How long audio written now takes to reach the line: the I2S buffer (a few frames) and the codec. Not
 * measured to the millisecond; the ticks are meant to be on the second to a few tens of milliseconds. */
#define OUT_LATENCY_US   20000
/* How long player_play_segments() takes to put its first sample in the output buffer: the task starts,
 * opens the pack and reads ahead. The voice is started this much earlier so it ends where planned. */
#define PLAYER_LATENCY_US 150000
/* The wall clock counts as set once it is past this (Nov 2023). */
#define TIME_OK_S        1700000000

#define CLK_NUMS 60

typedef struct {
    /* Read by the audio task (clk_overlay). */
    clk_style_t style;
    int64_t     pos_us;      /* wall-clock time of the first sample of the next frame */
    bool        synced;
    /* Telephony task only. */
    bool        voice_ok;    /* every clip the sentences use is in the pack */
    uint64_t    fem;         /* bit n: the pack has "n<n>f", the form said before hour, minute and second (French "une") */
    uint32_t    num_off[CLK_NUMS], word_off[CLK_WORDS];
    uint16_t    num_len[CLK_NUMS], word_len[CLK_WORDS];
    int64_t     mark_s;      /* the beep the current sentence is for */
    bool        planned, started;
    int64_t     start_us;
    volatile int64_t tick_end_us;      /* the soft ticks stop where the voice for tick_end_mark_s begins */
    volatile int64_t tick_end_mark_s;
    int64_t     lat_est_us;  /* how long the player really takes to start: learned from each sentence */
    int64_t     play_start_us;
    int64_t     plan_dur_us; /* what the planner expects the sentence to last */
    int         nsegs;
    player_seg_t segs[CLK_PLAN_MAX];
} clk_t;

static clk_t *s_clk[AUDIO_NUM_LINES];
/* The start-up delay learned so far, kept between calls so a new call starts with the last call's value. */
static int64_t s_lat_learned_us = PLAYER_LATENCY_US;

static int64_t wall_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

/* From the audio task, once per frame: adds this frame's ticks and tones. The frame's time is counted in
 * samples (the codec's clock is steadier than a task's wake-up) and pulled toward the wall clock a little each
 * frame, or jumped to it after a stall or a time step. */
static void clk_overlay(int line, int16_t *buf, size_t n, void *ctx)
{
    (void)line;
    clk_t *c = ctx;
    uint32_t sr = audio_sample_rate();
    int64_t now = wall_us() + OUT_LATENCY_US;
    if (!c->synced) {
        c->pos_us = now;
        c->synced = true;
    } else {
        int64_t err = now - c->pos_us;
        if (err > 40000 || err < -40000) c->pos_us = now;
        else c->pos_us += err / 64;
    }
    int64_t tick_end = c->tick_end_mark_s == clk_next_mark_s(c->style, c->pos_us / 1000000 * 1000000) ? c->tick_end_us : INT64_MAX;
    clk_render_ticks(c->style, c->pos_us, sr, buf, n, tick_end);
    c->pos_us += (int64_t)n * 1000000 / sr;
}

/* ---- the voice pack's clips ---- */

static bool scan_cb(const char *name, uint32_t off, uint32_t len, void *ctx)
{
    clk_t *c = ctx;
    uint16_t l = len > 0xFFFF ? 0xFFFF : (uint16_t)len;
    if (name[0] == 'n' && name[1] >= '0' && name[1] <= '9') {
        char *end;
        long v = strtol(name + 1, &end, 10);
        bool fem = !strcmp(end, "f");    /* every number the clock says comes before a feminine word */
        if ((fem || !*end) && v >= 0 && v < CLK_NUMS && (fem || !(c->fem >> v & 1))) {
            c->num_off[v] = off;
            c->num_len[v] = l;
            if (fem) c->fem |= 1ULL << v;
        }
        return true;
    }
    char t[16];
    for (int w = 0; w < CLK_WORDS; w++) {
        if (!strcmp(name, clk_clip_name((uint8_t)(CLK_W_AT_TONE + w), t, sizeof(t)))) {
            c->word_off[w] = off;
            c->word_len[w] = l;
            break;
        }
    }
    return true;
}

static bool clip_of(const clk_t *c, uint8_t clip, uint32_t *off, uint32_t *len)
{
    if (clip < CLK_NUMS) { *off = c->num_off[clip]; *len = c->num_len[clip]; }
    else if (clip >= CLK_W_AT_TONE && clip < CLK_W_END) { *off = c->word_off[clip - CLK_W_AT_TONE]; *len = c->word_len[clip - CLK_W_AT_TONE]; }
    else return false;
    return *len > 0;
}

/* Fills c->segs for one form of the sentence; its length in ms, or -1 if a clip is missing. */
static int build_segs(clk_t *c, const struct tm *lt, clk_zone_t z, bool dst, bool short_form)
{
    clk_plan_t p;
    clk_build_plan(&p, c->style, lt->tm_hour, lt->tm_min, lt->tm_sec, z, dst, short_form);
    int total = 0;
    for (int i = 0; i < p.n; i++) {
        uint32_t off, len;
        if (!clip_of(c, p.item[i].clip, &off, &len)) return -1;
        c->segs[i] = (player_seg_t){ .off = off, .len = len, .gap_ms = i + 1 < p.n ? p.item[i].gap_ms : 0 };
        total += (int)(len / 8) + c->segs[i].gap_ms;     /* 8 kHz mu-law: 8 bytes a millisecond */
    }
    c->nsegs = p.n;
    return total;
}

/* Decides how the sentence for the beep at mark_s is said (clk_choose_form()): fills c->segs and c->start_us,
 * or leaves c->nsegs 0 for no sentence this time. */
static void plan_voice(clk_t *c, int64_t mark_s, int64_t now)
{
    c->nsegs = 0;
    if (!c->voice_ok) return;
    time_t t = (time_t)mark_s;
    struct tm lt;
    localtime_r(&t, &lt);
    bool dst;
    clk_zone_t z = clk_zone_from_abbrev(tzname[lt.tm_isdst > 0 ? 1 : 0], &dst);
    int full_ms = build_segs(c, &lt, z, dst, false);
    int short_ms = c->style == CLK_STYLE_PHONE ? build_segs(c, &lt, z, dst, true) : -1;
    clk_form_t form = clk_choose_form(c->style, mark_s * 1000000, now, c->lat_est_us, full_ms, short_ms, &c->start_us);
    if (form == CLK_FORM_FULL) { build_segs(c, &lt, z, dst, false); c->plan_dur_us = (int64_t)full_ms * 1000; }
    else if (form == CLK_FORM_SHORT) { build_segs(c, &lt, z, dst, true); c->plan_dur_us = (int64_t)short_ms * 1000; }
    else c->nsegs = 0;
    if (c->nsegs) { c->tick_end_mark_s = mark_s; c->tick_end_us = c->start_us; }
    ESP_LOGD(TAG, "sentence for %lld: full %d ms, short %d ms -> form %d", (long long)mark_s, full_ms, short_ms, (int)form);
}

/* A sentence finished (or was cut short): how long it took beyond what the planner expected is the player's real
 * start-up delay. It was 150 ms in the plan; on a board whose file system had gone slow it was over a second, and the
 * beep came before the voice had finished. The next sentence is started that much earlier. */
static void voice_done(int line, void *ctx)
{
    (void)ctx;
    clk_t *c = (line >= 0 && line < AUDIO_NUM_LINES) ? s_clk[line] : NULL;
    if (!c || !c->play_start_us || c->plan_dur_us <= 0) return;
    int64_t took = wall_us() - c->play_start_us;
    int64_t delay = took - c->plan_dur_us;
    c->play_start_us = 0;
    if (delay < 20000 || delay > 4000000) return;   /* cut short by a key press, or nonsense */
    int64_t old = c->lat_est_us;
    c->lat_est_us = (old + 3 * delay) / 4;      /* mostly the newest: how late it is changes with the file system's mood */
    if (c->lat_est_us < PLAYER_LATENCY_US) c->lat_est_us = PLAYER_LATENCY_US;
    s_lat_learned_us = c->lat_est_us;
    ESP_LOGI(TAG, "line %d: sentence took %d ms more than planned: start-up estimate %d -> %d ms", line,
             (int)(delay / 1000), (int)(old / 1000), (int)(c->lat_est_us / 1000));
}

esp_err_t timeclock_start(int line, clk_style_t style)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return ESP_ERR_INVALID_ARG;
    if (time(NULL) < TIME_OK_S) return ESP_ERR_INVALID_STATE;
    timeclock_stop(line);
    clk_t *c = calloc(1, sizeof(*c));
    if (!c) return ESP_ERR_NO_MEM;
    c->style = style;
    c->lat_est_us = s_lat_learned_us;
    if (weather_pack_scan(scan_cb, c) == ESP_OK) {
        c->voice_ok = true;
        for (int i = 0; i < CLK_NUMS && c->voice_ok; i++) if (!c->num_len[i]) c->voice_ok = false;
        for (int i = 0; i < CLK_WORDS && c->voice_ok; i++) if (!c->word_len[i]) c->voice_ok = false;
    }
    ESP_LOGI(TAG, "line %d: %s clock, voice %s", line, style == CLK_STYLE_WWV ? "WWV" : "telephone",
             c->voice_ok ? "ready" : "not available (the voice pack is missing or has no clock words)");
    s_clk[line] = c;
    audio_set_tx_overlay(line, clk_overlay, c);
    return ESP_OK;
}

void timeclock_stop(int line)
{
    if (line < 0 || line >= AUDIO_NUM_LINES || !s_clk[line]) return;
    clk_t *c = s_clk[line];
    s_clk[line] = NULL;
    audio_set_tx_overlay(line, NULL, NULL);
    player_stop_and_wait(line, 150);
    vTaskDelay(pdMS_TO_TICKS(30));          /* the audio task may be inside its last call */
    free(c);
}

bool timeclock_active(int line)
{
    return line >= 0 && line < AUDIO_NUM_LINES && s_clk[line];
}

bool timeclock_voice_ready(int line)
{
    return timeclock_active(line) && s_clk[line]->voice_ok;
}

void timeclock_tick(int line)
{
    clk_t *c = (line >= 0 && line < AUDIO_NUM_LINES) ? s_clk[line] : NULL;
    if (!c || !c->voice_ok) return;
    int64_t now = wall_us();
    int64_t mark_s = clk_next_mark_s(c->style, now);
    if (c->mark_s != mark_s) {
        c->mark_s = mark_s;
        c->planned = c->started = false;
    }
    if (c->started) return;
    int64_t mark_us = mark_s * 1000000;
    if (!c->planned) {
        /* A minute's sentence is planned in the last 15 s; the telephone clock's, the whole 20 s. */
        int64_t window = c->style == CLK_STYLE_WWV ? 15000000 : (int64_t)CLK_PERIOD_S(c->style) * 1000000;
        if (mark_us - now > window) return;
        plan_voice(c, mark_s, now);
        c->planned = true;
    }
    if (c->nsegs == 0) { c->started = true; return; }
    if (now < c->start_us) return;
    c->started = true;
    c->play_start_us = wall_us();
    esp_err_t err = player_play_segments_lead(line, WEATHER_PACK_NAME, c->segs, (size_t)c->nsegs, 0, voice_done, NULL);
    if (err != ESP_OK) ESP_LOGW(TAG, "line %d: couldn't start the sentence: %s", line, esp_err_to_name(err));
}
