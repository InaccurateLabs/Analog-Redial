/* weather.c -- see weather.h. */
#include "weather.h"
#include "payphone.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "dialplan.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "aec.h"
#include "board.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "storage.h"
#include "wifi.h"

static const char *TAG = "weather";

#define NVS_NS           "weather"
#define CFG_VERSION      1
/* How often the forecast is fetched (daytime only: see tick()): every 2 hours if the current conditions are read out,
 * else every 4. A forecast older than that plus an hour isn't read out; a call for one then fetches it at once. */
#define REFRESH_NOW_US   (2LL * 3600 * 1000000)
#define REFRESH_DAY_US   (4LL * 3600 * 1000000)
#define STALE_EXTRA_US   (3600LL * 1000000)
#define RETRY_US         (5LL * 60 * 1000000)     /* after a failed fetch */
#define TICK_US          (60LL * 1000000)
/* A forecast fetch over TLS (only if plain HTTP stops working, see fetch()): with mbedTLS sizing its buffers per record (sdkconfig.defaults) it no longer needs a
 * 16 KB block in one piece (the biggest record Open-Meteo sends is 3.4 KB), but it still uses about 38 KB
 * at its peak: measured 2026-11-25 on a 2-line board, free memory fell from 46 KB to a low of 7.7 KB. So
 * the free-memory gate must sit above that peak plus a margin, or a fetch started at 37-43 KB would
 * run the board out of memory. (It used to be 48 KB free and a 20 KB block.) */
#define MIN_FREE_HEAP_PLAIN (20 * 1024)            /* over plain HTTP: two 1 KB buffers, the answer and its parse */
#define NET_JOB_WAIT_MS  120000                    /* for another download to finish */
#define MIN_FREE_HEAP    (44 * 1024)
#define MIN_BLOCK        (10 * 1024)
/* The voice pack comes in 16 KB records (measured from GitHub), so its download wants a block that size (a smaller one makes it resume at every record). */
#define MIN_FREE_HEAP_PACK (40 * 1024)
#define MIN_BLOCK_PACK     (17 * 1024)   /* one record is 16.7 KB; a download that loses its connection resumes */
/* Free memory and block above which the voice pack downloads with the web page still running. */
#define ROOMY_FREE       (68 * 1024)
#define ROOMY_BLOCK      (40 * 1024)
#define MAX_RESUMES      12                       /* voice pack: resumes in a row that bring no data before giving up */
#define PACK_CALL_WAIT_S 1800                     /* voice pack: how long a download waits for a call to end */
#define MAX_ATTEMPTS     400                      /* and connections in all (a 1.7 MB pack at one record each is about 100) */
#define JSON_MAX         4096
#define INDEX_MAX        8192
#define CHUNK            2048
#define INTERNAL_MIN_CAP (4u * 1024 * 1024)       /* below this (8 MB boards) the pack goes on a card, or is the half-size one */
#define INTERNAL_SMALL_CAP (3u * 512 * 1024)      /* room for the half-size pack and some recordings */
#define PACK_MIN         (100u * 1024)
#define PACK_MAX         (4u * 1024 * 1024)

/* Pauses after each piece, so the joins sound like speech. */
#define GAP_WORD     30
#define GAP_COMMA   150
#define GAP_SENTENCE 450

typedef struct {
    uint8_t version;
    weather_cfg_t cfg;
} saved_cfg_t;

typedef struct {
    bool    valid;
    bool    celsius;
    int     cur_temp, cur_code, hour;
    struct { int code, hi, lo, pop; } day[2];
    time_t  fetched;
    int64_t fetched_us;
} forecast_t;

static portMUX_TYPE  s_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t refresh_us(uint8_t parts) { return (parts & WEATHER_PART_NOW) ? REFRESH_NOW_US : REFRESH_DAY_US; }

static weather_cfg_t s_cfg = { .parts = WEATHER_PART_NOW | WEATHER_PART_TODAY | WEATHER_PART_TOMORROW };
static forecast_t    s_fc;
static weather_status_t s_st;
static volatile bool s_task_running, s_want_install, s_want_fetch;
static char          s_install_base[160];
static int64_t       s_last_try_us;

/* ---- settings ------------------------------------------------------------ */

static void cfg_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    saved_cfg_t sc;
    size_t len = sizeof(sc);
    if (nvs_get_blob(h, "cfg", &sc, &len) == ESP_OK && len == sizeof(sc) && sc.version == CFG_VERSION) {
        sc.cfg.place[sizeof(sc.cfg.place) - 1] = '\0';
        s_cfg = sc.cfg;
    }
    uint8_t sd = 0;
    if (nvs_get_u8(h, "pack_sd", &sd) == ESP_OK) s_st.pack_on_sd = sd;
    nvs_close(h);
}

static bool have_place(const weather_cfg_t *c) { return c->lat != 0.0 || c->lon != 0.0; }

static void update_dialplan(void)
{
    dialplan_set_weather(s_cfg.enabled && s_st.pack == WEATHER_PACK_READY);
}

weather_cfg_t weather_cfg(void)
{
    taskENTER_CRITICAL(&s_lock);
    weather_cfg_t c = s_cfg;
    taskEXIT_CRITICAL(&s_lock);
    return c;
}

esp_err_t weather_set_cfg(const weather_cfg_t *c)
{
    weather_cfg_t n = *c;
    n.place[sizeof(n.place) - 1] = '\0';
    if (n.lat < -90 || n.lat > 90 || n.lon < -180 || n.lon > 180) return ESP_ERR_INVALID_ARG;
    if (!(n.parts & (WEATHER_PART_NOW | WEATHER_PART_TODAY | WEATHER_PART_TOMORROW))) n.parts = WEATHER_PART_TODAY;
    weather_cfg_t old = weather_cfg();
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    saved_cfg_t sc = { .version = CFG_VERSION, .cfg = n };
    err = nvs_set_blob(h, "cfg", &sc, sizeof(sc));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;
    taskENTER_CRITICAL(&s_lock);
    s_cfg = n;
    bool refetch = n.lat != old.lat || n.lon != old.lon || n.celsius != old.celsius || (n.enabled && !old.enabled);
    if (refetch) s_fc.valid = false;
    taskEXIT_CRITICAL(&s_lock);
    update_dialplan();
    if (refetch && n.enabled) weather_refresh();
    return ESP_OK;
}

weather_status_t weather_status(void)
{
    taskENTER_CRITICAL(&s_lock);
    weather_status_t st = s_st;
    st.have_forecast = s_fc.valid;
    st.fetched = s_fc.valid ? s_fc.fetched : 0;
    taskEXIT_CRITICAL(&s_lock);
    return st;
}

static void set_msg(char *dst, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_msg(char *dst, size_t cap, const char *fmt, ...)
{
    char tmp[112];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    taskENTER_CRITICAL(&s_lock);
    snprintf(dst, cap, "%s", tmp);
    taskEXIT_CRITICAL(&s_lock);
}

/* ---- the voice pack ------------------------------------------------------ */

static uint32_t rd_u32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* The pack's "wxix" chunk as a NUL-terminated string (caller frees), or NULL. */
static char *read_index(void)
{
    storage_reader_t rd = { 0 };
    if (storage_read_open(WEATHER_PACK_NAME, &rd) != ESP_OK) return NULL;
    char *idx = NULL;
    uint8_t h[12];
    if (storage_read_chunk(&rd, h, 12) == 12 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVE", 4)) {
        size_t pos = 12;
        for (int guard = 0; guard < 8; guard++) {
            if (storage_read_chunk(&rd, h, 8) != 8) break;
            uint32_t sz = rd_u32(h + 4);
            pos += 8;
            if (!memcmp(h, "data", 4)) break;
            if (!memcmp(h, "wxix", 4)) {
                if (sz < 8 || sz > INDEX_MAX) break;
                idx = malloc(sz + 2);
                if (idx && storage_read_chunk(&rd, idx + 1, sz) == sz) {
                    idx[0] = '\n';          /* so every entry, the first too, follows a newline */
                    idx[sz + 1] = '\0';
                    if (strncmp(idx + 1, "AR-WX ", 6) != 0) { free(idx); idx = NULL; }
                } else {
                    free(idx);
                    idx = NULL;
                }
                break;
            }
            pos += sz + (sz & 1);
            if (storage_read_seek(&rd, pos) != ESP_OK) break;
        }
    }
    storage_read_close(&rd);
    return idx;
}

static bool index_lookup(const char *idx, const char *name, uint32_t *off, uint32_t *len)
{
    char key[24];
    snprintf(key, sizeof(key), "\n%s ", name);
    const char *p = strstr(idx, key);
    if (!p) return false;
    char *end;
    p += strlen(key);
    *off = (uint32_t)strtoul(p, &end, 10);
    if (end == p) return false;
    *len = (uint32_t)strtoul(end, NULL, 10);
    return *len > 0;
}

static void pack_check(void);
static bool (*s_line_busy)(void);   /* a phone is in use */
static bool (*s_web_pause)(void);
static bool (*s_web_resume)(void);
/* What the voice pack download took for itself, so it can hand both back for the length of a call. */
static bool s_pack_web_paused, s_pack_aec_freed;

/* The clips built into the firmware (the .wav files in assets) that a pack in another language can replace: it
 * carries them as "f_<name>". Where each is in the pack, kept from pack_check() so that playing a
 * prompt costs no read of the index: 8 bytes each, all zero for an English pack. */
static const char *const FIXED[] = {
    "operator", "operator_2line", "record_prompt", "am_greeting", "wrong_number", "timer_prompt", "timer_done",
    "alarm_prompt", "alarm_done", "msg_none", "msg_menu", "msg_next", "msg_menu_last", "jenny", "wifi_setup",
    "point", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
    "coin_deposit", "coin_thanks", "coin_nickel", "coin_dime", "coin_quarter",
};
#define FIXED_N (sizeof(FIXED) / sizeof(FIXED[0]))
static struct { uint32_t off, len; } s_fixed[FIXED_N];
static bool s_fixed_any;
static uint8_t s_bytes_per_ms = 8;   /* 8 kHz mu-law; 4 in the half-size pack */

uint32_t weather_pack_bytes_per_ms(void) { return s_bytes_per_ms; }

/* The payphone's "please deposit" with the board's own price in it: "coin_dep" <number> "coin_cents".
 * Looked up once per price. */
static struct { uint32_t off, len; } s_dep[3];
static int s_dep_price = -1;      /* the price s_dep was looked up for */

static bool index_lookup(const char *idx, const char *name, uint32_t *off, uint32_t *len);

static size_t deposit_segs(player_seg_t *segs)
{
    int price = payphone_cfg().price_cents;
    if (price != s_dep_price) {
        char num[8];
        snprintf(num, sizeof(num), "n%d", price);
        const char *want[3] = { "coin_dep", num, "coin_cents" };
        memset(s_dep, 0, sizeof(s_dep));
        char *idx = read_index();
        if (!idx) return 0;
        for (int i = 0; i < 3; i++) {
            uint32_t o, l;
            if (index_lookup(idx, want[i], &o, &l)) { s_dep[i].off = o; s_dep[i].len = l; }
        }
        free(idx);
        s_dep_price = price;
    }
    for (int i = 0; i < 3; i++) {
        if (!s_dep[i].len) return 0;      /* a price past the pack's numbers: the general message */
        segs[i] = (player_seg_t){ .off = s_dep[i].off, .len = s_dep[i].len, .gap_ms = i < 2 ? 60 : 0 };
    }
    return 3;
}

/* The language of a clip a speech server made, from the voice named in its tag ("redial-tts
 * voice=if_sara ..."; a Kokoro voice's first letter is its language). "" for anything else: a
 * recording, or a file of the user's from elsewhere. */
static const char *own_clip_lang(const char *name)
{
    storage_reader_t rd = { 0 };
    if (storage_read_open(name, &rd) != ESP_OK) return "";
    char h[160];
    size_t n = storage_read_chunk(&rd, h, sizeof(h));
    storage_read_close(&rd);
    static const char KEY[] = "redial-tts voice=";
    for (size_t i = 0; i + sizeof(KEY) <= n; i++) {
        if (memcmp(h + i, KEY, sizeof(KEY) - 1) != 0) continue;
        switch (h[i + sizeof(KEY) - 1]) {
        case 'a': case 'b': return "en";
        case 'f': return "fr";
        case 'i': return "it";
        case 'e': return "es";
        default:  return "";
        }
    }
    return "";
}

/* The table's entry for `name` if the pack's version is the one to play, else -1. A copy of the user's
 * comes first when it is a recording or speaks the pack's language; one a speech server spoke in another
 * language gives way (it is still there, and is heard again with a pack in its own language). */
static int pack_clip(const char *name)
{
    if (!s_fixed_any || s_st.pack != WEATHER_PACK_READY) return -1;
    size_t n = strlen(name);
    if (n < 5 || strcmp(name + n - 4, ".wav") != 0) return -1;
    for (size_t i = 0; i < FIXED_N; i++) {
        if (strlen(FIXED[i]) != n - 4 || strncmp(FIXED[i], name, n - 4) != 0) continue;
        if (!s_fixed[i].len) return -1;
        if (storage_has_own(name)) {
            const char *l = own_clip_lang(name);
            if (!l[0] || strcmp(l, s_st.pack_lang) == 0) return -1;
        }
        return (int)i;
    }
    return -1;
}

bool weather_pack_speaks(const char *name) { return pack_clip(name) >= 0; }

static size_t pack_alt(const char *name, char *alt_name, size_t alt_len, player_seg_t *segs)
{
    int i = pack_clip(name);
    if (i < 0) return 0;
    snprintf(alt_name, alt_len, "%s", WEATHER_PACK_NAME);
    if (strcmp(name, PAYPHONE_DEPOSIT_CLIP) == 0) {
        size_t n = deposit_segs(segs);
        if (n) return n;
    }
    segs[0] = (player_seg_t){ .off = s_fixed[i].off, .len = s_fixed[i].len, .gap_ms = 0 };
    return 1;
}

/* Is the file still there (or back)? The Storage tab, a card swap or an upload can change that behind
 * this module's back. Opening the file is all it takes; the full check only runs if the answer changed. */
void weather_pack_recheck(void)
{
    if (s_st.pack == WEATHER_PACK_INSTALLING) return;
    storage_reader_t rd = { 0 };
    bool there = storage_read_open(WEATHER_PACK_NAME, &rd) == ESP_OK;
    if (there) storage_read_close(&rd);
    if (there != (s_st.pack == WEATHER_PACK_READY)) pack_check();
}

/* The file was replaced (an upload under the pack's name): read it again. */
void weather_pack_changed(void)
{
    if (s_st.pack != WEATHER_PACK_INSTALLING) pack_check();
}

static void pack_check(void)
{
    char *idx = read_index();
    uint32_t size = 0;
    if (idx) {
        storage_reader_t rd = { 0 };
        if (storage_read_open(WEATHER_PACK_NAME, &rd) == ESP_OK) {
            size = (uint32_t)storage_read_size(&rd);
            storage_read_close(&rd);
        }
    }
    uint32_t mo, ml;
    bool no_clock = idx && !index_lookup(idx, "clk_at_tone", &mo, &ml);   /* the first clock word (timeclock) */
    char lang[4] = "en";
    const char *lp = idx ? strstr(idx, "\n#lang ") : NULL;
    if (lp) {
        lp += 7;
        size_t k = 0;
        while (k < sizeof(lang) - 1 && lp[k] >= 'a' && lp[k] <= 'z') { lang[k] = lp[k]; k++; }
        if (k) lang[k] = '\0';
    }
    s_bytes_per_ms = idx && strstr(idx, "\n#codec ima4\n") ? 4 : 8;
    bool any = false;
    s_fixed_any = false;   /* nothing plays from the table while it is rewritten */
    s_dep_price = -1;
    for (size_t i = 0; i < FIXED_N; i++) {
        char key[24];
        snprintf(key, sizeof(key), "f_%s", FIXED[i]);
        s_fixed[i].off = s_fixed[i].len = 0;
        if (idx && index_lookup(idx, key, &mo, &ml)) { s_fixed[i].off = mo; s_fixed[i].len = ml; any = true; }
    }
    s_fixed_any = any;
    taskENTER_CRITICAL(&s_lock);
    memcpy(s_st.pack_lang, lang, sizeof(s_st.pack_lang));
    if (s_st.pack != WEATHER_PACK_INSTALLING) {
        s_st.pack = idx ? WEATHER_PACK_READY : WEATHER_PACK_MISSING;
        s_st.pack_bytes = size;
        s_st.pack_no_clock = no_clock;
    }
    taskEXIT_CRITICAL(&s_lock);
    free(idx);
    update_dialplan();
}

const char *weather_pack_blocker(void)
{
    if (storage_cap_bytes_internal() >= INTERNAL_MIN_CAP) return NULL;
    if (storage_sd_present() || storage_cap_bytes_internal() >= INTERNAL_SMALL_CAP) return NULL;
    return "This board's internal storage is too small for the voice pack: insert a microSD card "
           "(set up on the Hardware tab).";
}

static esp_http_client_handle_t open_url_from(const char *url, uint32_t offset, int *status)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 20000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 1024,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return NULL;
    if (offset) {
        char range[32];
        snprintf(range, sizeof(range), "bytes=%u-", (unsigned)offset);
        esp_http_client_set_header(c, "Range", range);
    }
    if (esp_http_client_open(c, 0) != ESP_OK) { esp_http_client_cleanup(c); return NULL; }
    esp_http_client_fetch_headers(c);
    *status = esp_http_client_get_status_code(c);
    return c;
}

static esp_http_client_handle_t open_url(const char *url, int *status) { return open_url_from(url, 0, status); }

static void close_url(esp_http_client_handle_t c)
{
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
}

/* GETs a small body into a malloc'd NUL-terminated buffer (caller frees). */
static char *get_small(const char *url, int *status)
{
    *status = 0;
    esp_http_client_handle_t c = open_url(url, status);
    if (!c) return NULL;
    char *buf = malloc(JSON_MAX);
    int got = 0, n;
    if (buf && *status == 200) {
        while (got < JSON_MAX - 1 && (n = esp_http_client_read(c, buf + got, JSON_MAX - 1 - got)) > 0) got += n;
        buf[got] = '\0';
    }
    close_url(c);
    if (!buf || *status != 200 || got == 0) { free(buf); return NULL; }
    return buf;
}

static void remove_all_copies(void)
{
    for (int i = 0; i < 3 && storage_delete(WEATHER_PACK_NAME) == ESP_OK; i++) { }
}

/* Returns an error text, or NULL once the pack is installed. */
static const char *install(const char *base)
{
    const char *why = weather_pack_blocker();
    if (why) return why;
    /* An 8 MB board without a card gets the half-size pack: the same clips, 4 bits a sample. English has
     * none: its full pack is 1 MB, about what the others are at half size. */
    bool little = storage_cap_bytes_internal() < INTERNAL_MIN_CAP;
    bool to_sd = little && storage_sd_present();

    /* The pack in the board's language if the project has one, else the English one. */
    char lang[8];
    board_language_get(lang, sizeof(lang));
    if (strlen(lang) != 2) snprintf(lang, sizeof(lang), "en");
    const char *kind = little && !to_sd && strcmp(lang, "en") != 0 ? "_small" : "";
    char url[200];
    snprintf(url, sizeof(url), "%sweather_%s%s.json", base, lang, kind);
    int status;
    char *mj = get_small(url, &status);
    if (!mj && status == 404 && strcmp(lang, "en") != 0) {
        ESP_LOGI(TAG, "no voice pack in '%s': taking the English one", lang);
        snprintf(lang, sizeof(lang), "en");
        kind = "";
        snprintf(url, sizeof(url), "%sweather_en.json", base);
        mj = get_small(url, &status);
    }
    if (!mj) {
        static char e[64];
        snprintf(e, sizeof(e), "couldn't get the pack's description (HTTP %d)", status);
        return e;
    }
    cJSON *j = cJSON_Parse(mj);
    free(mj);
    cJSON *jsize = cJSON_GetObjectItem(j, "size"), *jsha = cJSON_GetObjectItem(j, "sha256");
    uint32_t size = cJSON_IsNumber(jsize) ? (uint32_t)jsize->valuedouble : 0;
    char want_sha[65] = "";
    if (cJSON_IsString(jsha) && strlen(jsha->valuestring) == 64) snprintf(want_sha, sizeof(want_sha), "%s", jsha->valuestring);
    cJSON_Delete(j);
    if (size < PACK_MIN || size > PACK_MAX || !want_sha[0]) return "the pack's description looks wrong";

    if (!to_sd) {
        /* Never make room by evicting recordings: say so instead. */
        size_t mine = 0;
        storage_reader_t rd = { 0 };
        if (!s_st.pack_on_sd && storage_read_open(WEATHER_PACK_NAME, &rd) == ESP_OK) {
            mine = storage_read_size(&rd);
            storage_read_close(&rd);
        }
        if (storage_free_bytes_internal() + mine < size + 128 * 1024)
            return "not enough free space in internal storage: delete some recordings first";
    }

    taskENTER_CRITICAL(&s_lock);
    s_st.pack = WEATHER_PACK_INSTALLING;
    s_st.pack_bytes = size;
    s_st.pack_done = 0;
    taskEXIT_CRITICAL(&s_lock);
    dialplan_set_weather(false);
    remove_all_copies();

    storage_writer_t w;
    esp_err_t werr = to_sd ? storage_write_begin(WEATHER_PACK_NAME, size, &w)
                           : storage_write_begin_local(WEATHER_PACK_NAME, size, &w);
    if (werr != ESP_OK) return "couldn't start writing the pack to storage";

    snprintf(url, sizeof(url), "%sweather_%s%s.pak", base, lang, kind);
    uint8_t *buf = malloc(CHUNK);
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    uint32_t total = 0;
    const char *err = buf ? NULL : "out of memory";
    int64_t t_start = esp_timer_get_time(), t_read = 0, t_write = 0, t_hash = 0;
    int resumes = 0, slow_writes = 0, writes = 0;
    int64_t max_write = 0;
    /* A TLS record needs a 16.7 KB block, and on a board with little memory a small allocation made in
     * the middle of the download can split the block it would have used: the connection then fails
     * partway (seen on the payphone, 2026-12-22, at 60 to 380 KB). So a broken connection is opened
     * again where it stopped (an HTTP range request); the checksum covers the joined pieces. */
    uint32_t last_total = 0;
    int stalled = 0;   /* resumes in a row that brought nothing: a big pack may need many that do */
    for (int attempt = 0; !err && total < size; attempt++) {
        if (attempt > 0) {
            stalled = total > last_total ? 0 : stalled + 1;
            last_total = total;
            if (stalled > MAX_RESUMES || attempt > MAX_ATTEMPTS) { err = "the download stopped early: try again"; break; }
            ESP_LOGW(TAG, "voice pack: connection lost at %u KB (%u KB free, largest block %u KB): resuming",
                     (unsigned)(total / 1024), (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024),
                     (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024));
            vTaskDelay(pdMS_TO_TICKS(200));
            resumes++;
        }
        status = 0;                     /* not the last request's, if this one never connects */
        esp_http_client_handle_t c = open_url_from(url, total, &status);
        if (!c || (total ? status != 206 : status != 200)) {
            if (c) close_url(c);
            if (attempt == 0 || status == 200 || status == 416) {   /* the server won't do ranges, or said no */
                static char e[64];
                if (status) snprintf(e, sizeof(e), "couldn't download the pack (HTTP %d)", status);
                else        snprintf(e, sizeof(e), "couldn't connect to download the pack");
                err = e;
            }
            continue;
        }
        int quiet = 0;
        bool for_call = false;
        while (total < size) {
            /* A phone was picked up: the storage writes and the encryption make its sound break up
             * (electrical, 2026-12-30: a distorted dial tone). Stop here and carry on after the call. */
            if (s_line_busy && s_line_busy()) { for_call = true; break; }
            int64_t t0 = esp_timer_get_time();
            int n = esp_http_client_read(c, (char *)buf, (int)(size - total < CHUNK ? size - total : CHUNK));
            int64_t t1 = esp_timer_get_time();
            t_read += t1 - t0;
            if (n > 0) {
                quiet = 0;
                mbedtls_sha256_update(&sha, buf, (size_t)n);
                int64_t t2 = esp_timer_get_time();
                t_hash += t2 - t1;
                esp_err_t we = storage_write_chunk(&w, buf, (size_t)n);
                int64_t dw = esp_timer_get_time() - t2;
                t_write += dw;
                writes++;
                if (dw > 100000) slow_writes++;
                if (dw > max_write) max_write = dw;
                if (we != ESP_OK) { err = "writing to storage failed"; break; }
                total += (uint32_t)n;
                taskENTER_CRITICAL(&s_lock);
                s_st.pack_done = total;
                taskEXIT_CRITICAL(&s_lock);
            } else if (esp_http_client_is_complete_data_received(c) || ++quiet > 6 || n < 0) {
                break;
            }
        }
        close_url(c);
        if (for_call) {
            ESP_LOGI(TAG, "voice pack: a phone is in use: download paused at %u KB", (unsigned)(total / 1024));
            set_msg(s_st.pack_msg, sizeof(s_st.pack_msg), "Paused while a phone is in use...");
            bool had_web = s_pack_web_paused, had_aec = s_pack_aec_freed;
            if (had_aec) { aec_restore_buffers(); s_pack_aec_freed = false; }
            if (had_web && s_web_resume) { s_web_resume(); s_pack_web_paused = false; }
            int waited = 0;
            while (s_line_busy() && waited++ < PACK_CALL_WAIT_S) vTaskDelay(pdMS_TO_TICKS(1000));
            if (s_line_busy()) { err = "stopped: a phone stayed in use. Try again after the call"; break; }
            vTaskDelay(pdMS_TO_TICKS(2000));
            ESP_LOGI(TAG, "voice pack: phones idle again: carrying on");
            if (had_aec) s_pack_aec_freed = aec_release_buffers();
            if (had_web && s_web_pause) s_pack_web_paused = s_web_pause();
            set_msg(s_st.pack_msg, sizeof(s_st.pack_msg), "Downloading...");
            last_total = total > 0 ? total - 1 : 0;   /* not a resume that brought nothing */
        }
    }
    free(buf);
    ESP_LOGI(TAG, "voice pack: %u KB in %.1f s (network %.1f s, checksum %.1f s, storage %.1f s, %d resumes); %d writes, %d over 100 ms, slowest %.0f ms",
             (unsigned)(total / 1024), (esp_timer_get_time() - t_start) / 1e6, t_read / 1e6, t_hash / 1e6,
             t_write / 1e6, resumes, writes, slow_writes, max_write / 1e3);
    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    if (!err && total != size) err = "the download stopped early: try again";
    if (err) { storage_write_abort(&w); remove_all_copies(); return err; }
    if (storage_write_end(&w) != ESP_OK) { remove_all_copies(); return "saving the pack failed"; }
    char got_sha[65];
    for (int i = 0; i < 32; i++) sprintf(got_sha + i * 2, "%02x", digest[i]);
    if (strcmp(got_sha, want_sha) != 0) { remove_all_copies(); return "the download was damaged (checksum): try again"; }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "pack_sd", to_sd);
        nvs_commit(h);
        nvs_close(h);
    }
    taskENTER_CRITICAL(&s_lock);
    s_st.pack_on_sd = to_sd;
    taskEXIT_CRITICAL(&s_lock);
    return NULL;
}

esp_err_t weather_remove_pack(void)
{
    if (s_st.pack == WEATHER_PACK_INSTALLING) return ESP_ERR_INVALID_STATE;
    remove_all_copies();
    pack_check();
    return ESP_OK;
}

/* ---- the forecast -------------------------------------------------------- */

static int arr_int(cJSON *obj, const char *key, int i, int dflt)
{
    cJSON *a = cJSON_GetObjectItem(obj, key);
    cJSON *v = cJSON_IsArray(a) ? cJSON_GetArrayItem(a, i) : NULL;
    return cJSON_IsNumber(v) ? (int)lround(v->valuedouble) : dflt;
}

/* Plain HTTP: the TLS handshake took some 45 KB at its peak, by far the most memory this board ever
 * needs at once, every few hours, for public data. The place is rounded to 0.01 degree (about 1 km),
 * since it travels unencrypted; the forecast's own grid is coarser than that. If Open-Meteo ever stops
 * answering plain HTTP and redirects, s_need_tls sends it the old way.
 * Returns an error text, or NULL with the new forecast in s_fc. */
static bool s_need_tls;

static const char *fetch(void)
{
    weather_cfg_t c = weather_cfg();
    if (!have_place(&c)) return "no place picked yet";
    char url[360];
    snprintf(url, sizeof(url),
             "%s://api.open-meteo.com/v1/forecast?latitude=%.2f&longitude=%.2f"
             "&current=temperature_2m,weather_code"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
             "&temperature_unit=%s&timezone=auto&forecast_days=2",
             s_need_tls ? "https" : "http", c.lat, c.lon, c.celsius ? "celsius" : "fahrenheit");
    int status;
    char *body = get_small(url, &status);
    if (!body) {
        static char e[64];
        if (!s_need_tls && status >= 300 && status < 400) s_need_tls = true;   /* worker() tries again */
        snprintf(e, sizeof(e), status ? "Open-Meteo answered HTTP %d" : "couldn't reach Open-Meteo", status);
        return e;
    }
    cJSON *j = cJSON_Parse(body);
    free(body);
    cJSON *cur = cJSON_GetObjectItem(j, "current"), *daily = cJSON_GetObjectItem(j, "daily");
    cJSON *ct = cJSON_GetObjectItem(cur, "temperature_2m"), *cc = cJSON_GetObjectItem(cur, "weather_code");
    cJSON *ctime = cJSON_GetObjectItem(cur, "time");
    forecast_t f = { 0 };
    if (cJSON_IsNumber(ct) && cJSON_IsNumber(cc) && cJSON_IsObject(daily) &&
        arr_int(daily, "temperature_2m_max", 1, -999) != -999) {
        f.valid = true;
        f.celsius = c.celsius;
        f.cur_temp = (int)lround(ct->valuedouble);
        f.cur_code = cc->valueint;
        f.hour = (cJSON_IsString(ctime) && strlen(ctime->valuestring) >= 13) ? atoi(ctime->valuestring + 11) : 12;
        for (int d = 0; d < 2; d++) {
            f.day[d].code = arr_int(daily, "weather_code", d, 0);
            f.day[d].hi   = arr_int(daily, "temperature_2m_max", d, 0);
            f.day[d].lo   = arr_int(daily, "temperature_2m_min", d, 0);
            f.day[d].pop  = arr_int(daily, "precipitation_probability_max", d, 0);
        }
        f.fetched = time(NULL);
        f.fetched_us = esp_timer_get_time();
    }
    cJSON_Delete(j);
    if (!f.valid) return "Open-Meteo's answer was missing something";
    taskENTER_CRITICAL(&s_lock);
    s_fc = f;
    taskEXIT_CRITICAL(&s_lock);
    const char *u = f.celsius ? "C" : "F";
    ESP_LOGI(TAG, "forecast: now %d %s (code %d), today %d/%d %s %d%% rain, tomorrow %d/%d %s %d%% rain",
             f.cur_temp, u, f.cur_code, f.day[0].hi, f.day[0].lo, u, f.day[0].pop,
             f.day[1].hi, f.day[1].lo, u, f.day[1].pop);
    return NULL;
}

/* ---- the background worker ----------------------------------------------- */

static bool kick(void);

static bool heap_ok(void)
{
    return heap_caps_get_free_size(MALLOC_CAP_8BIT) >= MIN_FREE_HEAP &&
           heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= MIN_BLOCK;
}

static bool heap_ok_pack(void)
{
    return heap_caps_get_free_size(MALLOC_CAP_8BIT) >= MIN_FREE_HEAP_PACK &&
           heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= MIN_BLOCK_PACK;
}

/* The forecast gate (MIN_FREE_HEAP) sits only a little below this board's normal free memory, and the check
 * runs at the moment of the click that asked for it, while the board is also building the web page: free
 * memory dips under the gate for a moment and a fetch that would have fitted is refused. So: give that a
 * moment to finish, and if memory is still short with no call running, hand back the echo cancellers'
 * buffers (about 13 KB for two lines) for the download and take them again afterwards. */
void weather_set_web_hooks(bool (*pause)(void), bool (*resume)(void)) { s_web_pause = pause; s_web_resume = resume; }

static const char *with_memory(const char *(*job)(void), const char *short_msg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));
    if (!net_job_begin(NET_JOB_WAIT_MS)) return "another download is running, will retry";
    bool freed = false;
    mem_job_begin();
    if (!heap_ok()) {
        freed = aec_release_buffers();
        if (freed)
            ESP_LOGI(TAG, "freed echo-canceller memory for the download: %u bytes free, largest block %u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
    /* The TLS handshake takes some 45 KB at its peak. With the web page's task and a page being sent still in
     * memory, electrical (two lines, 54 KB free when idle) went down to 652 bytes free during a forecast fetch
     * (2026-12-24) and the handshake failed. Not roomy: stop the web page for the few seconds the fetch takes. */
    bool web_paused = false;
    if (s_web_pause && !(heap_caps_get_free_size(MALLOC_CAP_8BIT) >= ROOMY_FREE &&
                         heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= ROOMY_BLOCK))
        web_paused = s_web_pause();
    const char *err = job();
    if (web_paused && s_web_resume) s_web_resume();
    if (err && !heap_ok()) {   /* failed and memory still short: say how much */
        static char m[96];
        snprintf(m, sizeof(m), "%s (%u KB free, needs %u)", short_msg,
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024), (unsigned)(MIN_FREE_HEAP / 1024));
        err = m;
    }
    if (freed) aec_restore_buffers();
    mem_job_end();
    net_job_end();
    return err;
}

/* The voice pack download, with the same care as the forecast: give the click's page a moment to finish, then,
 * if memory is still short and no call is running, hand back the echo cancellers' buffers for the download. */
static const char *with_memory_pack(const char *base)
{
    vTaskDelay(pdMS_TO_TICKS(1500));
    if (!net_job_begin(NET_JOB_WAIT_MS)) return "another download is running: try again in a few minutes";
    s_pack_aec_freed = false;
    mem_job_begin();
    if (!heap_ok_pack()) {
        s_pack_aec_freed = aec_release_buffers();
        if (s_pack_aec_freed)
            ESP_LOGI(TAG, "freed echo-canceller memory for the voice pack: %u bytes free, largest block %u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
    /* Not roomy: stop the web page for the download. Its task stack is the one big free block, and the
     * download wants a 16.7 KB block for each record: on a 1-line payphone with 64 KB free and a 29 KB
     * block it failed (2026-12-22) as soon as the page's own requests and the storage writes had
     * split the block. A board with plenty keeps its page, and its progress bar, up. */
    s_pack_web_paused = false;
    bool roomy = heap_caps_get_free_size(MALLOC_CAP_8BIT) >= ROOMY_FREE &&
                 heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= ROOMY_BLOCK;
    if (!roomy && s_web_pause) s_pack_web_paused = s_web_pause();
    if (s_pack_web_paused)
        ESP_LOGI(TAG, "web page paused for the voice pack: %u KB free, largest block %u KB",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024));
    /* Pausing the page frees its 16 KB stack, which alone is just short of the 16.7 KB a record needs: the
     * block grows once the page's connections have closed and their memory joins it, which can take most of
     * a minute (electrical, 2026-12-30: refused at once, fine a minute later). So wait for it, up to 90 s,
     * unless someone picks up a phone. */
    for (int i = 0; i < 30 && !heap_ok_pack() && !(s_line_busy && s_line_busy()); i++) {
        if (i == 0) {
            ESP_LOGI(TAG, "voice pack: waiting for memory to free up (up to 90 s)");
            set_msg(s_st.pack_msg, sizeof(s_st.pack_msg), "Waiting for free memory (up to 90 seconds)...");
        }
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
    static char m[128];
    const char *err;
    if (heap_ok_pack()) {
        err = install(base);
        if (err && !s_pack_web_paused && s_web_pause && strstr(err, "stopped early")) {
            /* The running page got in the way: once more without it. */
            s_pack_web_paused = s_web_pause();
            ESP_LOGW(TAG, "voice pack download failed with the web page running: trying again without it");
            if (s_pack_web_paused) err = install(base);
        }
    } else {
        snprintf(m, sizeof(m), "short of memory after waiting 90 s: try again or restart the board (%u KB free, largest block %u KB)",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024));
        err = m;
    }
    if (s_pack_web_paused && s_web_resume) s_web_resume();   /* if it can't start, the web watchdog keeps trying */
    if (s_pack_aec_freed) aec_restore_buffers();
    mem_job_end();
    net_job_end();
    return err;
}

static const char *do_fetch(void) { return heap_ok() ? fetch() : "short of memory, will retry"; }

static void worker(void *arg)
{
    (void)arg;
    if (s_want_install) {
        s_want_install = false;
        const char *err = with_memory_pack(s_install_base);
        taskENTER_CRITICAL(&s_lock);
        if (s_st.pack == WEATHER_PACK_INSTALLING) s_st.pack = WEATHER_PACK_MISSING;
        taskEXIT_CRITICAL(&s_lock);
        if (err) {
            ESP_LOGW(TAG, "voice pack: %s", err);
            set_msg(s_st.pack_msg, sizeof(s_st.pack_msg), "Failed: %s", err);
        } else {
            set_msg(s_st.pack_msg, sizeof(s_st.pack_msg), "Installed");
        }
        pack_check();
        if (!err && s_cfg.enabled) s_want_fetch = true;
    }
    if (s_want_fetch) {
        s_want_fetch = false;
        s_last_try_us = esp_timer_get_time();
        const char *err = NULL;
        if (!s_need_tls) err = heap_caps_get_free_size(MALLOC_CAP_8BIT) >= MIN_FREE_HEAP_PLAIN
                             ? fetch() : "short of memory, will retry";
        if (s_need_tls) err = with_memory(do_fetch, "short of memory, will retry");
        if (err) ESP_LOGW(TAG, "forecast: %s", err);
        set_msg(s_st.fetch_msg, sizeof(s_st.fetch_msg), "%s", err ? err : "");
    }
    s_task_running = false;
    if (s_want_install || s_want_fetch) kick();   /* asked for while this run was busy */
    vTaskDelete(NULL);
}

/* Starts the worker unless it's running (it picks up any new request before it ends). */
static bool kick(void)
{
    if (s_task_running) return true;
    s_task_running = true;
    if (xTaskCreate(worker, "weather", 6144, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        s_task_running = false;
        ESP_LOGW(TAG, "couldn't start the worker task");
        return false;
    }
    return true;
}

void weather_set_busy_hook(bool (*busy)(void)) { s_line_busy = busy; }

static void tick(void *arg)
{
    (void)arg;
    /* A pack copied on by hand, or on a card inserted since: notice it. */
    if (s_st.pack == WEATHER_PACK_MISSING && !s_task_running) pack_check();
    weather_cfg_t c = weather_cfg();
    if (!c.enabled || !have_place(&c) || !net_is_up()) return;
    int64_t now = esp_timer_get_time();
    taskENTER_CRITICAL(&s_lock);
    bool due = !s_fc.valid || now - s_fc.fetched_us >= refresh_us(c.parts);
    taskEXIT_CRITICAL(&s_lock);
    if (due && s_line_busy && s_line_busy()) return;   /* not during a call: the next tick looks again */
    /* Not at night: the quiet hours leave the radio and the forecast alone (a call still fetches one). */
    if (due && !board_quiet_hours_active() && (s_last_try_us == 0 || now - s_last_try_us >= RETRY_US)) {
        s_want_fetch = true;
        kick();
    }
}

void weather_refresh(void)
{
    s_last_try_us = 0;
    s_want_fetch = true;
    kick();
}

esp_err_t weather_install(const char *base)
{
    if (s_st.pack == WEATHER_PACK_INSTALLING || s_want_install) return ESP_ERR_INVALID_STATE;
    snprintf(s_install_base, sizeof(s_install_base), "%s", base ? base : WEATHER_PACK_BASE);
    set_msg(s_st.pack_msg, sizeof(s_st.pack_msg), "Downloading...");
    taskENTER_CRITICAL(&s_lock);
    s_st.pack = WEATHER_PACK_INSTALLING;   /* shown at once; install() sets the size */
    s_st.pack_done = 0;
    taskEXIT_CRITICAL(&s_lock);
    s_want_install = true;
    if (!kick()) {
        s_want_install = false;
        taskENTER_CRITICAL(&s_lock);
        s_st.pack = WEATHER_PACK_MISSING;
        taskEXIT_CRITICAL(&s_lock);
        set_msg(s_st.pack_msg, sizeof(s_st.pack_msg), "Failed: the board is short of memory right now: try again");
        pack_check();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void weather_init(void)
{
    cfg_load();
    pack_check();
    player_set_alt(pack_alt);
    const esp_timer_create_args_t ta = { .callback = tick, .name = "weather" };
    esp_timer_handle_t t;
    if (esp_timer_create(&ta, &t) == ESP_OK) esp_timer_start_periodic(t, TICK_US);
}

/* ---- the report ---------------------------------------------------------- */

#define PLAN_MAX 48

typedef struct {
    char     name[PLAN_MAX][24];   /* as long as weather_pack_scan() reads: "c_freezing_drizzle" is 18 */
    uint16_t gap[PLAN_MAX];
    int      n;
} plan_t;

static void add(plan_t *p, const char *name, uint16_t gap)
{
    if (p->n >= PLAN_MAX) return;
    snprintf(p->name[p->n], sizeof(p->name[0]), "%s", name);
    p->gap[p->n++] = gap;
}

static void add_num(plan_t *p, int v, uint16_t gap)
{
    if (v < 0) { add(p, "minus", GAP_WORD); v = -v; }
    if (v > 110) v = 110;
    char n[8];
    snprintf(n, sizeof(n), "n%d", v);
    add(p, n, gap);
}

/* Open-Meteo's WMO weather code -> the pack's phrase for it. */
static const char *cond(int code)
{
    switch (code) {
        case 0:  return "c_clear";
        case 1:  return "c_mostly_clear";
        case 2:  return "c_partly_cloudy";
        case 3:  return "c_cloudy";
        case 45: case 48: return "c_fog";
        case 51: case 53: case 55: return "c_drizzle";
        case 56: case 57: return "c_freezing_drizzle";
        case 61: return "c_light_rain";
        case 63: return "c_rain";
        case 65: return "c_heavy_rain";
        case 66: case 67: return "c_freezing_rain";
        case 71: case 77: return "c_light_snow";
        case 73: return "c_snow";
        case 75: return "c_heavy_snow";
        case 80: case 81: return "c_showers";
        case 82: return "c_heavy_showers";
        case 85: case 86: return "c_snow_showers";
        case 95: return "c_thunder";
        case 96: case 99: return "c_thunder_hail";
        default: return code < 3 ? "c_clear" : "c_cloudy";
    }
}

static bool snowy(int code) { return (code >= 71 && code <= 77) || code == 85 || code == 86; }

static void add_chance(plan_t *p, int code, int pop)
{
    if (pop < 20) return;
    add_num(p, (pop + 5) / 10 * 10, GAP_WORD);
    add(p, snowy(code) ? "pct_snow" : "pct_rain", GAP_SENTENCE);
}

static void add_day(plan_t *p, const char *label, int code, int hi, int lo, int pop)
{
    add(p, label, GAP_COMMA);
    add(p, cond(code), GAP_COMMA);
    add(p, "high", GAP_WORD);
    add_num(p, hi, GAP_WORD);
    add(p, "low", GAP_WORD);
    add_num(p, lo, GAP_SENTENCE);
    add_chance(p, code, pop);
}

static void build(plan_t *p, const forecast_t *f, uint8_t parts)
{
    p->n = 0;
    add(p, "intro", GAP_SENTENCE);
    if (parts & WEATHER_PART_NOW) {
        add(p, "now", GAP_COMMA);
        add(p, cond(f->cur_code), GAP_COMMA);
        add(p, "and", GAP_WORD);
        add_num(p, f->cur_temp, GAP_WORD);
        add(p, "degrees", GAP_SENTENCE);
    }
    if (parts & WEATHER_PART_TODAY) {
        if (f->hour < 17) {
            add_day(p, "today", f->day[0].code, f->day[0].hi, f->day[0].lo, f->day[0].pop);
        } else {
            /* Evening: today's high is past; tomorrow's low is the coming night's. */
            add(p, "tonight", GAP_COMMA);
            add(p, "low_only", GAP_WORD);
            add_num(p, f->day[1].lo, GAP_SENTENCE);
        }
    }
    if (parts & WEATHER_PART_TOMORROW)
        add_day(p, "tomorrow", f->day[1].code, f->day[1].hi, f->day[1].lo, f->day[1].pop);
}

static bool fresh(forecast_t *out)
{
    taskENTER_CRITICAL(&s_lock);
    *out = s_fc;
    taskEXIT_CRITICAL(&s_lock);
    return out->valid && esp_timer_get_time() - out->fetched_us < refresh_us(weather_cfg().parts) + STALE_EXTRA_US;
}

bool weather_fetch_needed(void)
{
    forecast_t f;
    if (s_st.pack != WEATHER_PACK_READY || fresh(&f)) return false;
    weather_refresh();
    return s_task_running;
}

bool weather_fetching(void)
{
    forecast_t f;
    return s_task_running && !fresh(&f);
}

/* Words for the text version (numbers are written as digits). */
static const struct { const char *name, *text; } WORDS[] = {
    { "intro", "Here's the weather." }, { "now", "Right now," }, { "and", "and" }, { "degrees", "degrees." },
    { "today", "Today," }, { "tonight", "Tonight," }, { "tomorrow", "Tomorrow," },
    { "high", "with a high of" }, { "low", "and a low of" }, { "low_only", "a low of" },
    { "pct_rain", "percent chance of rain." }, { "pct_snow", "percent chance of snow." }, { "minus", "minus" },
    { "c_clear", "clear skies," }, { "c_mostly_clear", "mostly clear," }, { "c_partly_cloudy", "partly cloudy," },
    { "c_cloudy", "cloudy," }, { "c_fog", "foggy," }, { "c_drizzle", "drizzle," },
    { "c_freezing_drizzle", "freezing drizzle," }, { "c_light_rain", "light rain," }, { "c_rain", "rain," },
    { "c_heavy_rain", "heavy rain," }, { "c_freezing_rain", "freezing rain," }, { "c_light_snow", "light snow," },
    { "c_snow", "snow," }, { "c_heavy_snow", "heavy snow," }, { "c_showers", "rain showers," },
    { "c_heavy_showers", "heavy rain showers," }, { "c_snow_showers", "snow showers," },
    { "c_thunder", "thunderstorms," }, { "c_thunder_hail", "thunderstorms with hail," },
};

size_t weather_report_text(char *buf, size_t cap, char sep)
{
    if (!cap) return 0;
    buf[0] = '\0';
    forecast_t f;
    if (!fresh(&f)) return snprintf(buf, cap, "(no forecast yet)");
    plan_t *p = malloc(sizeof(*p));
    if (!p) return 0;
    build(p, &f, weather_cfg().parts);
    size_t off = 0;
    bool lead = false;        /* the last piece was a number that begins its phrase ("30 percent chance...") */
    for (int i = 0; i < p->n && off + 1 < cap; i++) {
        const char *t = NULL;
        char num[8];
        bool is_num = false;
        if (p->name[i][0] == 'n' && p->name[i][1] >= '0' && p->name[i][1] <= '9') {
            snprintf(num, sizeof(num), "%s", p->name[i] + 1);
            t = num;
            is_num = true;
        }
        for (size_t k = 0; !t && k < sizeof(WORDS) / sizeof(WORDS[0]); k++)
            if (!strcmp(WORDS[k].name, p->name[i])) t = WORDS[k].text;
        const char *txt = t ? t : p->name[i];
        bool stop = p->gap[i] >= GAP_SENTENCE && txt[strlen(txt) - 1] != '.';
        /* What belongs to the phrase before: a number or "minus" after words that lead to it, and the words after a number
         * that begins one or before a full stop's "degrees". */
        bool after_words = i && (!strcmp(p->name[i - 1], "and") || !strcmp(p->name[i - 1], "high") ||
                                 !strcmp(p->name[i - 1], "low") || !strcmp(p->name[i - 1], "low_only"));
        bool minus = !strcmp(p->name[i], "minus"), was_minus = i && !strcmp(p->name[i - 1], "minus");
        bool join = after_words || was_minus || lead || !strcmp(p->name[i], "degrees");
        lead = is_num && !join;
        char gap[2] = { join ? ' ' : sep, '\0' };
        int w = snprintf(buf + off, cap - off, "%s%s%s", !off || was_minus ? "" : gap, minus ? "-" : txt, stop ? "." : "");
        if (w > 0) off += (size_t)w < cap - off ? (size_t)w : cap - off - 1;
    }
    free(p);
    /* A capital after each full stop (the clips' texts are lower-case where they join). */
    for (size_t i = 0; i < off; i++)
        if (buf[i] >= 'a' && buf[i] <= 'z' && (i == 0 || (i >= 2 && (buf[i - 1] == ' ' || buf[i - 1] == sep) && buf[i - 2] == '.')))
            buf[i] -= 32;
    return off;
}

esp_err_t weather_pack_scan(weather_pack_scan_fn fn, void *ctx)
{
    char *idx = read_index();
    if (!idx) return ESP_ERR_NOT_FOUND;
    /* "AR-WX 1" first line, then one "<name> <offset> <length>" per line (idx starts with a newline). */
    for (char *line = strchr(idx + 1, '\n'); line; ) {
        char *next = strchr(line + 1, '\n');
        char name[24];
        unsigned long off, len;
        if (sscanf(line + 1, "%23s %lu %lu", name, &off, &len) == 3 && len > 0 && !fn(name, (uint32_t)off, (uint32_t)len, ctx))
            break;
        line = next;
    }
    free(idx);
    return ESP_OK;
}

esp_err_t weather_play(int line, player_done_cb_t done_cb, void *ctx)
{
    char *idx = read_index();
    if (!idx) return ESP_ERR_NOT_FOUND;
    plan_t *p = malloc(sizeof(*p));
    player_seg_t *segs = malloc(PLAN_MAX * sizeof(*segs));
    esp_err_t err = ESP_ERR_NO_MEM;
    if (p && segs) {
        forecast_t f;
        if (fresh(&f)) {
            build(p, &f, weather_cfg().parts);
        } else {
            p->n = 0;
            add(p, "unavailable", 0);
            weather_refresh();
        }
        size_t n = 0;
        for (int i = 0; i < p->n; i++) {
            uint32_t off, len;
            if (!index_lookup(idx, p->name[i], &off, &len)) {
                ESP_LOGW(TAG, "voice pack has no '%s'", p->name[i]);
                continue;
            }
            segs[n++] = (player_seg_t){ .off = off, .len = len, .gap_ms = p->gap[i] };
        }
        err = n ? player_play_segments(line, WEATHER_PACK_NAME, segs, n, done_cb, ctx) : ESP_ERR_NOT_FOUND;
    }
    free(segs);
    free(p);
    free(idx);
    return err;
}
