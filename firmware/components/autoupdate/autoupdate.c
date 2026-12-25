/* autoupdate.c -- see autoupdate.h. */
#include "autoupdate.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "activity.h"
#include "aec.h"
#include "board.h"
#include "board_config.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "telephony.h"
#include "wifi.h"

static const char *TAG = "autoupdate";

#define NVS_NS        "autoupd"
#define TICK_MS       30000
#define RETRY_S       300
#define MAX_TRIES     6              /* per night */
#define CHUNK         2048
#define MANIFEST_MAX  4096   /* release.py keeps manifests under 2,900 bytes for older firmware (3072 here) */
#define MIN_FREE_HEAP (48 * 1024)
/* The TLS receive buffer is the one big allocation: 16 KB of record plus ~0.4 KB of
 * overhead (CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN). 18 KB leaves room for that; a
 * board with the web page paused measured 19.5-21 KB. */
#define MIN_BLOCK     (18 * 1024)
/* Images may only come from the project's own firmware branch. */
#define TRUSTED_PREFIX "https://raw.githubusercontent.com/InaccurateLabs/Analog-Redial/firmware/"

volatile uint32_t g_autoupdate_progress;

static autoupdate_cfg_t s_cfg = { .enabled = false, .hour = 2 };
static char             s_status[360];
static volatile bool    s_busy;
static volatile bool    s_dl;                 /* autoupdate_downloading() */
static char             s_dl_ver[24];
static volatile uint32_t s_dl_got, s_dl_size;
static volatile bool    s_now;
static volatile bool    s_slot_taken;
static TaskHandle_t     s_task;
static int              s_done_day = -1;     /* tm_year*400 + tm_yday of the last finished night */
static int              s_tries;

/* The update boot: when the running firmware can't spare one ~17 KB block for
 * the secure download even with the echo cancellers' buffers and the web
 * server's stack handed back, the board restarts into a boot that brings up only
 * Wi-Fi and the line interface (no audio, telephony, VoIP, echo canceller or
 * web server), checks and installs from there, and restarts normally. The
 * request survives the software restart in RTC memory; it is taken once, so
 * it can't loop. */
#define LEAN_MAGIC 0x55504454u      /* "UPDT" */
static RTC_NOINIT_ATTR uint32_t s_lean_magic;
static RTC_NOINIT_ATTR uint32_t s_lean_manual;
static RTC_NOINIT_ATTR uint32_t s_lean_block;   /* largest block (bytes) the normal boot had, all it could free */
static bool             s_lean;     /* running in the update boot */

/* ---- the spare slot ----------------------------------------------------- */

static portMUX_TYPE s_slot_lock = portMUX_INITIALIZER_UNLOCKED;

bool autoupdate_claim_slot(void)
{
    bool ok;
    portENTER_CRITICAL(&s_slot_lock);
    ok = !s_slot_taken;
    if (ok) s_slot_taken = true;
    portEXIT_CRITICAL(&s_slot_lock);
    return ok;
}

void autoupdate_release_slot(void) { s_slot_taken = false; }

/* ---- config / status ----------------------------------------------------- */

autoupdate_cfg_t autoupdate_get(void) { return s_cfg; }
const char *autoupdate_status(void) { return s_status; }
bool autoupdate_busy(void) { return s_busy; }

bool autoupdate_downloading(char *version, size_t version_len, int *percent)
{
    if (!s_dl) return false;
    if (version && version_len) snprintf(version, version_len, "%s", s_dl_ver);
    if (percent) *percent = s_dl_size ? (int)((uint64_t)s_dl_got * 100 / s_dl_size) : 0;
    return true;
}

static void set_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_status(const char *fmt, ...)
{
    char msg[sizeof(s_status) - 24];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (s_lean)   /* say where the check ran, and with how much memory */
        snprintf(msg + strlen(msg), sizeof(msg) - strlen(msg),
                 " (in an update boot, %u KB free; the normal boot's largest block was %u.%u KB)",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024),
                 (unsigned)(s_lean_block / 1024), (unsigned)(s_lean_block % 1024 * 10 / 1024));
    time_t now = time(NULL);
    struct tm lt;
    char stamp[24] = "";
    if (now > 1700000000) {
        localtime_r(&now, &lt);
        strftime(stamp, sizeof(stamp), "%b %d %H:%M", &lt);
    }
    size_t w = (size_t)snprintf(s_status, sizeof(s_status), "%s%s", stamp, stamp[0] ? ": " : "");
    if (w < sizeof(s_status)) strlcat(s_status, msg, sizeof(s_status));
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "last", s_status);
        nvs_commit(h);
        nvs_close(h);
    }
    activity_log("Automatic update: %s", msg);
    ESP_LOGI(TAG, "%s", msg);
}

static void autoupdate_task(void *arg);

/* The 6 KB task starts only once it has something to do: at boot when automatic updates are on, else
 * when they're turned on or Check now is pressed. Off is the default, and the idle task kept 6 KB on
 * every board. Once started it stays (turning updates off again just makes it idle). */
static void start_task(void)
{
    static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    static bool started;
    bool go = false;
    portENTER_CRITICAL(&mux);
    if (!started) { started = go = true; }
    portEXIT_CRITICAL(&mux);
    if (go && xTaskCreate(autoupdate_task, "autoupd", 6144, NULL, tskIDLE_PRIORITY + 1, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        portENTER_CRITICAL(&mux);
        started = false;
        portEXIT_CRITICAL(&mux);
    }
}

esp_err_t autoupdate_set(bool enabled, int hour)
{
    if (hour < 0 || hour > 23) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, "en", enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(h, "hour", (uint8_t)hour);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;
    s_cfg.enabled = enabled;
    s_cfg.hour = hour;
    s_done_day = -1;      /* a changed hour counts from now */
    s_tries = 0;
    ESP_LOGI(TAG, "automatic updates %s, at %02d:00", enabled ? "on" : "off", hour);
    if (enabled) start_task();
    return ESP_OK;
}

esp_err_t autoupdate_set_beta(bool beta)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, "beta", beta ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;
    if (beta != s_cfg.beta) { s_done_day = -1; s_tries = 0; }   /* tonight's check counts for the new channel */
    s_cfg.beta = beta;
    ESP_LOGI(TAG, "update channel: %s", beta ? "beta" : "stable");
    return ESP_OK;
}

void autoupdate_check_now(void)
{
    s_now = true;
    start_task();
    if (s_task) xTaskNotifyGive(s_task);
}

/* ---- version / manifest -------------------------------------------------- */

/* A release version as four numbers: "v1.5.0" -> 1,5,0,FINAL and
 * "v1.5.0-beta.2" -> 1,5,0,2, so every beta sorts below its own release (semver
 * order). false for anything else, e.g. "-dirty" or "-2-gabc123": a
 * development build. */
#define FINAL 0x7fffffff
static bool parse_release(const char *v, int out[4])
{
    if (*v == 'v') v++;
    int used = 0;
    if (sscanf(v, "%d.%d.%d%n", &out[0], &out[1], &out[2], &used) < 3) return false;
    v += used;
    out[3] = FINAL;
    if (*v == '\0') return true;
    int beta = 0;
    used = 0;
    if (sscanf(v, "-beta.%d%n", &beta, &used) < 1 || v[used] != '\0' || beta < 1) return false;
    out[3] = beta;
    return true;
}

static bool newer(const int a[4], const int b[4])
{
    for (int i = 0; i < 4; i++) if (a[i] != b[i]) return a[i] > b[i];
    return false;
}

typedef struct {
    char version[24];
    char url[200];
    char sha256[65];
    uint32_t size;
} release_t;

static esp_http_client_handle_t open_url(const char *url, int timeout_ms, int64_t *len, int *status)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = timeout_ms,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 1024,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return NULL;
    if (esp_http_client_open(c, 0) != ESP_OK) { esp_http_client_cleanup(c); return NULL; }
    *len = esp_http_client_fetch_headers(c);
    *status = esp_http_client_get_status_code(c);
    return c;
}

/* 0 = got the manifest. Fills rel (url/sha/size empty if nothing for this
 * board). With only_if_newer (the beta manifest, read after the stable one),
 * rel is left as it is unless this manifest is a newer release with an image
 * for this board; one release_t, so the check doesn't need more stack. */
static int fetch_manifest(const char *url, release_t *rel, bool only_if_newer)
{
    if (!only_if_newer) memset(rel, 0, sizeof(*rel));
    int64_t len = 0;
    int status = 0;
    esp_http_client_handle_t c = open_url(url, 15000, &len, &status);
    if (!c) return -1;
    char *buf = malloc(MANIFEST_MAX);
    int got = 0, n;
    if (buf && status == 200) {
        while (got < MANIFEST_MAX - 1 && (n = esp_http_client_read(c, buf + got, MANIFEST_MAX - 1 - got)) > 0) got += n;
        buf[got] = '\0';
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    int rc = -2;
    if (buf && status == 200 && got > 0) {
        cJSON *j = cJSON_Parse(buf);
        cJSON *ver = cJSON_GetObjectItem(j, "version");
        cJSON *base = cJSON_GetObjectItem(j, "base");
        cJSON *img = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "images"), BOARD_IMAGE_ID);
        if (cJSON_IsString(ver)) {
            rc = 0;
            cJSON *file = cJSON_GetObjectItem(img, "file");
            cJSON *sha = cJSON_GetObjectItem(img, "sha256");
            cJSON *size = cJSON_GetObjectItem(img, "size");
            bool usable = cJSON_IsString(file) && cJSON_IsString(sha) && cJSON_IsNumber(size) &&
                          strlen(sha->valuestring) == 64;
            if (only_if_newer) {
                int have[4], cand[4];
                bool have_ok = rel->url[0] && parse_release(rel->version, have);
                if (!usable || !parse_release(ver->valuestring, cand) || (have_ok && !newer(cand, have)))
                    usable = false;
                else
                    memset(rel, 0, sizeof(*rel));
            }
            if (!only_if_newer || usable)
                snprintf(rel->version, sizeof(rel->version), "%s", ver->valuestring);
            if (usable) {
                snprintf(rel->url, sizeof(rel->url), "%s%s",
                         cJSON_IsString(base) ? base->valuestring : TRUSTED_PREFIX, file->valuestring);
                snprintf(rel->sha256, sizeof(rel->sha256), "%s", sha->valuestring);
                rel->size = (uint32_t)size->valuedouble;
            }
        }
        cJSON_Delete(j);
    } else if (status != 200 && status != 0) {
        rc = -3;
    }
    free(buf);
    return rc;
}

/* ---- download + install ---------------------------------------------------- */

static bool lines_idle(void)
{
    return s_lean || telephony_lines_free();
}

/* Before a restart: also no timer or ring-back waiting. */
static bool restart_ok(void)
{
    return s_lean || telephony_restart_ok();
}

/* Finds board_image_marker's id in the streamed image (same check as the web upload). */
typedef struct { uint8_t carry[64]; size_t carry_len; char found[32]; } id_scan_t;

static void id_scan(id_scan_t *s, const uint8_t *data, size_t n)
{
    if (s->found[0]) return;
    const char *m = board_image_marker;
    size_t plen = (size_t)(strchr(m, '\x02') - m) + 1;
    while (n > 0) {
        uint8_t win[sizeof(s->carry) + CHUNK];
        size_t wn = s->carry_len;
        memcpy(win, s->carry, wn);
        size_t take = n < sizeof(win) - wn ? n : sizeof(win) - wn;
        memcpy(win + wn, data, take);
        wn += take; data += take; n -= take;
        size_t keep_from = wn > sizeof(s->carry) ? wn - sizeof(s->carry) : 0;
        for (size_t i = 0; i + plen <= wn; i++) {
            if (win[i] != 0x01 || memcmp(win + i, m, plen) != 0) continue;
            size_t j = i + plen, k = 0;
            while (j < wn && (isalnum(win[j]) || win[j] == '_' || win[j] == '/') && k < sizeof(s->found) - 1)
                s->found[k++] = (char)win[j++];
            if (j < wn && win[j] == 0x03) { s->found[k] = '\0'; return; }
            s->found[0] = '\0';
            if (j < wn) continue; /* false prefix match inside window */
            keep_from = i;
            break;
        }
        s->carry_len = wn - keep_from;
        if (s->carry_len > sizeof(s->carry)) s->carry_len = sizeof(s->carry);
        memmove(s->carry, win + wn - s->carry_len, s->carry_len);
    }
}

/* A ranged request for bytes [from, to]. The download is fetched in pieces so a
 * dropped connection (a busy or marginal Wi-Fi link, a board short of memory)
 * costs one piece, not the whole image: the piece is simply asked for again from
 * where it stopped. */
#define SEGMENT (256 * 1024)

static esp_http_client_handle_t open_range(const char *url, uint32_t from, uint32_t to, int *status)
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
    char range[40];
    snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)from, (unsigned)to);
    esp_http_client_set_header(c, "Range", range);
    if (esp_http_client_open(c, 0) != ESP_OK) { esp_http_client_cleanup(c); return NULL; }
    esp_http_client_fetch_headers(c);
    *status = esp_http_client_get_status_code(c);
    return c;
}

/* Returns an error text, or NULL once the image is written and set as the next boot. */
static const char *install(const release_t *rel)
{
    if (strncmp(rel->url, TRUSTED_PREFIX, strlen(TRUSTED_PREFIX)) != 0) return "the release points somewhere unexpected";
    if (rel->size < 400000 || rel->size > 0x300000) return "the release has an odd size";
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target || target->size < rel->size) return "no spare firmware slot big enough";

    uint8_t *chunk = malloc(CHUNK);
    if (!chunk) return "out of memory";
    esp_ota_handle_t oh = 0;
    const char *err = NULL;
    if (esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &oh) != ESP_OK) {
        free(chunk);
        return "couldn't start writing to flash";
    }
    board_led_set_state(BOARD_LED_OTA_UPDATING);
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    id_scan_t scan = {0};
    uint32_t total = 0;
    int fails = 0, pieces = 0;
    int64_t t0 = esp_timer_get_time();

    while (!err && total < rel->size) {
        if (esp_timer_get_time() - t0 > 20LL * 60 * 1000000) { err = "the download took too long"; break; }
        uint32_t end = total + SEGMENT < rel->size ? total + SEGMENT : rel->size;   /* exclusive */
        int status = 0;
        esp_http_client_handle_t c = open_range(rel->url, total, end - 1, &status);
        if (c && status != 206 && !(status == 200 && total == 0)) {
            esp_http_client_close(c); esp_http_client_cleanup(c);
            c = NULL;
        }
        uint32_t before = total;
        if (c) {
            pieces++;
            int n, quiet = 0;
            while (total < end) {
                n = esp_http_client_read(c, (char *)chunk, (int)(end - total < CHUNK ? end - total : CHUNK));
                if (n > 0) {
                    quiet = 0;
                    mbedtls_sha256_update(&sha, chunk, (size_t)n);
                    id_scan(&scan, chunk, (size_t)n);
                    if (esp_ota_write(oh, chunk, (size_t)n) != ESP_OK) { err = "writing to flash failed"; break; }
                    total += (uint32_t)n;
                    s_dl_got = total;
                    g_autoupdate_progress++;
                } else if (esp_http_client_is_complete_data_received(c) || ++quiet > 6) {
                    break;   /* a timed-out read (n < 0) gets a few more tries before the piece is redone */
                }
            }
            esp_http_client_close(c);
            esp_http_client_cleanup(c);
        }
        if (err) break;
        if (total > before) {
            fails = 0;
        } else if (++fails > 10) {
            err = "the connection kept dropping";
        } else {
            ESP_LOGW(TAG, "no data at byte %u (piece %d, free heap %u) -- trying again", (unsigned)total, pieces,
                     (unsigned)esp_get_free_heap_size());
            vTaskDelay(pdMS_TO_TICKS(3000));
        }
        vTaskDelay(1);   /* let Wi-Fi and the web server breathe */
    }

    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    free(chunk);
    if (!err && total != rel->size) err = "the download stopped early";
    if (!err) {
        char hexd[65];
        for (int i = 0; i < 32; i++) sprintf(hexd + i * 2, "%02x", digest[i]);
        if (strcasecmp(hexd, rel->sha256) != 0) err = "the download's checksum doesn't match";
    }
    if (err) { esp_ota_abort(oh); board_led_set_state(BOARD_LED_OK); return err; }
    ESP_LOGI(TAG, "downloaded %u bytes in %d piece(s), %d s", (unsigned)total, pieces,
             (int)((esp_timer_get_time() - t0) / 1000000));
    if (esp_ota_end(oh) != ESP_OK) err = "that isn't a valid firmware image";
    else if (strcmp(scan.found, BOARD_IMAGE_ID) != 0) err = "that image is for a different board";
    else if (esp_ota_set_boot_partition(target) != ESP_OK) err = "couldn't set it as the next boot";
    if (err) board_led_set_state(BOARD_LED_OK);
    return err;
}

/* ---- one pass ------------------------------------------------------------- */

static bool (*s_web_pause)(void);
static bool (*s_web_resume)(void);

void autoupdate_set_web_hooks(bool (*pause)(void), bool (*resume)(void))
{
    s_web_pause = pause;
    s_web_resume = resume;
}

/* Start the web server again after a check. If its 32 KB stack no longer fits
 * (something took part of the space meanwhile), restart, if no phone needs the
 * board; otherwise the web server's watchdog keeps trying and restarts later. */
static void web_resume_or_restart(void)
{
    if (s_web_resume && s_web_resume()) return;
    if (!restart_ok()) return;
    set_status("the web page couldn't start again after the check: restarting");
    vTaskDelay(pdMS_TO_TICKS(1500));
    fflush(stdout);
    esp_restart();
}

static bool heap_ok(void)
{
    return heap_caps_get_free_size(MALLOC_CAP_8BIT) >= MIN_FREE_HEAP &&
           heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= MIN_BLOCK;
}

static void save_done_day(int day)
{
    s_done_day = day;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "done", day);
        nvs_commit(h);
        nvs_close(h);
    }
}

static int today(void)
{
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    return lt.tm_year * 400 + lt.tm_yday;
}

static void start_update_boot(bool manual)
{
    set_status("not enough free memory with everything running (%u KB free, largest block %u KB): "
               "restarting to check for updates with the phone features paused for a minute",
               (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024),
               (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024));
    if (!manual) save_done_day(today());   /* the normal boot afterwards doesn't run tonight's check again */
    s_lean_manual = manual;
    s_lean_block = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    s_lean_magic = LEAN_MAGIC;
    vTaskDelay(pdMS_TO_TICKS(1500));
    fflush(stdout);
    esp_restart();
}

/* true = this night is finished (done, or nothing more worth trying); false = try again later. */
static bool run_locked(bool manual)
{
    const esp_app_desc_t *app = esp_app_get_description();
    int cur[4];
    bool is_release = parse_release(app->version, cur);
    if (!wifi_is_connected()) return false;
    if (!lines_idle()) { if (manual) set_status("a phone is in use: try again in a few minutes"); return false; }
    bool aec_freed = false, web_paused = false;
    if (!heap_ok()) {
        if (s_lean) {
            set_status("not enough free memory even with the phone features paused (%u KB free, largest block %u KB)",
                       (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024),
                       (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024));
            return true;
        }
        /* Like the weather download: hand back the echo cancellers' buffers first. */
        aec_freed = aec_release_buffers();
        if (!heap_ok() && s_web_pause) {
            /* Then stop the web page for the check: its task stack is the one big free block. */
            if (manual) vTaskDelay(pdMS_TO_TICKS(3000));   /* let the page that asked load first */
            web_paused = s_web_pause();
            ESP_LOGI(TAG, "web page paused for the check: %u KB free, largest block %u KB",
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024),
                     (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024));
        }
        if (!heap_ok()) {
            bool wait = (manual || is_release) && !restart_ok();
            if ((manual || is_release) && !wait) start_update_boot(manual);   /* last resort: restarts; doesn't return */
            if (web_paused) web_resume_or_restart();   /* a development build isn't replaced anyway */
            if (aec_freed) aec_restore_buffers();
            if (wait && manual) set_status("the check needs a restart, and a timer or call is waiting: try again later");
            return !wait;
        }
    }
    if (!autoupdate_claim_slot()) {
        if (web_paused) web_resume_or_restart();
        if (aec_freed) aec_restore_buffers();
        if (manual) set_status("an upload is in progress");
        return false;
    }

    bool finished = true;
    release_t rel;
    s_dl_ver[0] = '\0';
    s_dl_got = s_dl_size = 0;
    s_dl = true;   /* pages wait while the board talks to GitHub */
    int rc = fetch_manifest(AUTOUPDATE_MANIFEST_URL, &rel, false);
    /* Beta channel: a newer test release replaces it. No beta.json, or a
     * failed read, leaves the stable one: a beta board never stops updating. */
    if (rc == 0 && s_cfg.beta) fetch_manifest(AUTOUPDATE_BETA_URL, &rel, true);
    int latest[4];
    if (rc != 0) {
        set_status("couldn't read the release list from GitHub (%s)", rc == -3 ? "server error" : "no connection");
        finished = false;
    } else if (!parse_release(rel.version, latest)) {
        set_status("the release list has an odd version (%s)", rel.version);
    } else if (!is_release) {
        set_status("latest release is %s; this is a development build (%s), so it isn't replaced "
                   "automatically. Install a release once with Check for updates to start nightly updates",
                   rel.version, app->version);
    } else if (!newer(latest, cur)) {
        set_status("up to date (%s%s)", app->version, s_cfg.beta ? ", beta channel" : "");
    } else if (!rel.url[0]) {
        set_status("%s is out, but not for this board (%s)", rel.version, BOARD_IMAGE_ID);
    } else {
        set_status("installing %s over %s...", rel.version, app->version);
        snprintf(s_dl_ver, sizeof(s_dl_ver), "%s", rel.version);
        s_dl_size = rel.size;
        const char *err = install(&rel);
        s_dl = false;
        if (err) {
            set_status("%s failed: %s", rel.version, err);
            finished = false;
        } else {
            if (restart_ok()) {
                set_status("installed %s, restarting to use it", rel.version);
            } else {
                /* As long as it takes: this used to restart after 30 minutes even in the middle of a call.
                 * Meanwhile the web page and the echo cancellers come back, and other downloads may run. */
                set_status("installed %s: restarting to use it once no phone is in use and no timer is running", rel.version);
                if (web_paused && s_web_resume) s_web_resume();
                if (aec_freed) aec_restore_buffers();
                net_job_end();
                while (!restart_ok()) vTaskDelay(pdMS_TO_TICKS(10000));
            }
            vTaskDelay(pdMS_TO_TICKS(1500));
            fflush(stdout);
            esp_restart();
        }
    }
    s_dl = false;
    autoupdate_release_slot();
    if (web_paused) web_resume_or_restart();
    if (aec_freed) aec_restore_buffers();
    return finished;
}

static bool run_once(bool manual)
{
    if (!net_job_begin(120000)) {
        if (manual) set_status("another download is running: try again in a few minutes");
        return false;
    }
    bool finished = run_locked(manual);
    net_job_end();
    return finished;
}

static void autoupdate_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(TICK_MS));
        if (s_now) {
            s_now = false;
            s_busy = true;
            run_once(true);
            s_busy = false;
            continue;
        }
        if (!s_cfg.enabled) continue;
        time_t now = time(NULL);
        if (now < 1700000000) continue;            /* clock not set yet */
        struct tm lt;
        localtime_r(&now, &lt);
        int day = lt.tm_year * 400 + lt.tm_yday;
        if (lt.tm_hour != s_cfg.hour || day == s_done_day) {
            if (lt.tm_hour != s_cfg.hour) s_tries = 0;
            continue;
        }
        static int64_t next_try_us;
        if (esp_timer_get_time() < next_try_us) continue;
        s_busy = true;
        bool finished = run_once(false);
        s_busy = false;
        if (finished || ++s_tries >= MAX_TRIES) save_done_day(day);
        else next_try_us = esp_timer_get_time() + (int64_t)RETRY_S * 1000000;
    }
}

static void load_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t en = 0, hour = 2, beta = 0;
        int32_t done = -1;
        nvs_get_u8(h, "en", &en);
        nvs_get_u8(h, "beta", &beta);
        s_cfg.beta = beta != 0;
        if (nvs_get_u8(h, "hour", &hour) == ESP_OK && hour > 23) hour = 2;
        s_cfg.enabled = en != 0;
        s_cfg.hour = hour;
        if (nvs_get_i32(h, "done", &done) == ESP_OK) s_done_day = (int)done;
        size_t sz = sizeof(s_status);
        nvs_get_str(h, "last", s_status, &sz);
        nvs_close(h);
    }
}

bool autoupdate_update_boot_pending(void)
{
    bool pending = s_lean_magic == LEAN_MAGIC && esp_reset_reason() == ESP_RST_SW;
    s_lean_magic = 0;   /* taken once: whatever happens next, the boot after it is a normal one */
    return pending;
}

void autoupdate_update_boot_run(void)
{
    s_lean = true;
    load_cfg();
    ESP_LOGW(TAG, "update boot (%s check): %u bytes free, largest block %u",
             s_lean_manual ? "requested" : "nightly",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    for (int i = 0; i < 120 && !wifi_is_connected(); i++) vTaskDelay(pdMS_TO_TICKS(500));
    for (int i = 0; i < 30 && time(NULL) < 1700000000; i++) vTaskDelay(pdMS_TO_TICKS(500));   /* for the status's time */
    if (wifi_is_connected()) run_once(true);   /* installs and restarts if there's a newer release */
    else set_status("the update boot couldn't join Wi-Fi: it will try again next time");
    vTaskDelay(pdMS_TO_TICKS(500));
    fflush(stdout);
    esp_restart();
}

void autoupdate_init(void)
{
    load_cfg();
    if (s_cfg.enabled) start_task();
    if (s_cfg.enabled) ESP_LOGI(TAG, "automatic updates on, at %02d:00 local time, %s channel", s_cfg.hour,
                                s_cfg.beta ? "beta" : "stable");
}
