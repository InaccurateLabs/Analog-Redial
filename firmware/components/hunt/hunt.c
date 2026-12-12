#include "hunt.h"
#include "dialplan.h"
#include "storage.h"
#include "speech.h"
#include "homecall.h"
#include "activity.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "hunt";

#define NVS_NS     "hunt"
#define FILE_NAME  ".hunt.txt"
#define WRONG_CLIP "hunt_wrong.wav"
#define WRONG_MAX  200

typedef struct {
    hunt_clue_t c;
    char       *text;
} rec_t;

static rec_t             s_clue[HUNT_CLUES_MAX];
static int               s_n;
static uint16_t          s_next_id = 1;
static hunt_cfg_t        s_cfg = { .enabled = false, .in_order = true, .timeout_h = 24, .ring_delay_s = 30,
                                   .repeat_offer = true };
static char              s_wrong[WRONG_MAX];
#define REPEAT_DEFAULT   "To hear that again, dial 2."
static char              s_repeat[WRONG_MAX] = REPEAT_DEFAULT;
static int               s_last_heard = -1;  /* the last clue played on this board (replay code) */
static int               s_progress = -1;
static int64_t           s_progress_ts;      /* time(NULL), or 0 while the clock isn't set */
static int64_t           s_progress_up_s;    /* uptime of the last progress, for a clock that isn't set */
static SemaphoreHandle_t s_mu;
static hunt_ring_fn      s_ring_fn;

static void lock(void)   { xSemaphoreTake(s_mu, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mu); }

static bool    clock_set(void) { return time(NULL) > 1700000000; }
static int64_t uptime_s(void)  { return esp_timer_get_time() / 1000000; }

void hunt_clip_name(uint16_t id, char *out, size_t len) { snprintf(out, len, "hunt_%u.wav", (unsigned)id); }

/* ---- saving ---- */

static void save_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "en", s_cfg.enabled);
    nvs_set_u8(h, "order", s_cfg.in_order);
    nvs_set_u16(h, "tmo_h", s_cfg.timeout_h);
    nvs_set_u16(h, "delay", s_cfg.ring_delay_s);
    nvs_set_u16(h, "nextid", s_next_id);
    nvs_set_str(h, "wrong", s_wrong);
    nvs_set_u8(h, "rep", s_cfg.repeat_offer);
    nvs_set_str(h, "rep_text", s_repeat);
    nvs_set_str(h, "replay", s_cfg.replay_code);
    nvs_commit(h);
    nvs_close(h);
}

static void save_progress(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i16(h, "prog", (int16_t)s_progress);
    nvs_set_i64(h, "ts", s_progress_ts);
    nvs_commit(h);
    nvs_close(h);
}

static esp_err_t save_clues(void)
{
    size_t total = 0;
    char row[HUNT_TEXT_MAX + 48];
    for (int i = 0; i < s_n; i++)
        total += (size_t)snprintf(row, sizeof(row), "%u\t%s\t%s\t%s\n", (unsigned)s_clue[i].c.id,
                                  s_clue[i].c.code, s_clue[i].c.ring, s_clue[i].text);
    if (total == 0) { storage_delete(FILE_NAME); return ESP_OK; }
    storage_writer_t w;
    esp_err_t err = storage_write_begin_local(FILE_NAME, total, &w);
    for (int i = 0; err == ESP_OK && i < s_n; i++) {
        int n = snprintf(row, sizeof(row), "%u\t%s\t%s\t%s\n", (unsigned)s_clue[i].c.id,
                         s_clue[i].c.code, s_clue[i].c.ring, s_clue[i].text);
        err = storage_write_chunk(&w, row, (size_t)n);
    }
    if (err == ESP_OK) err = storage_write_end(&w);
    else storage_write_abort(&w);
    return err;
}

/* The hunt's codes are live only while it's on. */
static void register_codes(void)
{
    dialplan_extra_t x[HUNT_CLUES_MAX + 1];
    size_t n = 0;
    for (int i = 0; s_cfg.enabled && i < s_n; i++) {
        if (!s_clue[i].c.code[0]) continue;
        memset(&x[n], 0, sizeof(x[n]));
        snprintf(x[n].code, sizeof(x[n].code), "%s", s_clue[i].c.code);
        x[n].kind = ACT_HUNT;
        x[n].arg = i;
        n++;
    }
    if (s_cfg.enabled && s_cfg.replay_code[0] && n < HUNT_CLUES_MAX) {
        memset(&x[n], 0, sizeof(x[n]));
        snprintf(x[n].code, sizeof(x[n].code), "%s", s_cfg.replay_code);
        x[n].kind = ACT_HUNT;
        x[n].arg = -1;
        n++;
    }
    dialplan_set_extras(DIALPLAN_OWNER_HUNT, x, n);
}

/* ---- loading ---- */

static void load_clues(void)
{
    storage_reader_t r;
    if (storage_read_open(FILE_NAME, &r) != ESP_OK) return;
    char chunk[256], line[HUNT_TEXT_MAX + 48];
    size_t ll = 0, n;
    while ((n = storage_read_chunk(&r, chunk, sizeof(chunk))) > 0) {
        for (size_t i = 0; i < n; i++) {
            if (chunk[i] != '\n') { if (ll < sizeof(line) - 1) line[ll++] = chunk[i]; continue; }
            line[ll] = '\0';
            ll = 0;
            char *f[4] = { line, NULL, NULL, NULL };
            for (int k = 1; k < 4; k++) {
                f[k] = f[k - 1] ? strchr(f[k - 1], '\t') : NULL;
                if (f[k]) *f[k]++ = '\0';
            }
            long id = strtol(f[0], NULL, 10);
            if (!f[3] || id <= 0 || id > 65535 || s_n >= HUNT_CLUES_MAX) continue;
            rec_t *c = &s_clue[s_n];
            memset(c, 0, sizeof(*c));
            c->c.id = (uint16_t)id;
            snprintf(c->c.code, sizeof(c->c.code), "%s", f[1]);
            snprintf(c->c.ring, sizeof(c->c.ring), "%s", f[2]);
            c->text = strndup(f[3], HUNT_TEXT_MAX - 1);
            if (!c->text) continue;
            if (c->c.id >= s_next_id) s_next_id = c->c.id + 1;
            s_n++;
        }
    }
    storage_read_close(&r);
}

void hunt_init(void)
{
    s_mu = xSemaphoreCreateMutex();
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v;
        uint16_t u;
        int16_t p;
        if (nvs_get_u8(h, "en", &v) == ESP_OK) s_cfg.enabled = v;
        if (nvs_get_u8(h, "order", &v) == ESP_OK) s_cfg.in_order = v;
        if (nvs_get_u16(h, "tmo_h", &u) == ESP_OK) s_cfg.timeout_h = u;
        if (nvs_get_u16(h, "delay", &u) == ESP_OK) s_cfg.ring_delay_s = u;
        if (nvs_get_u16(h, "nextid", &u) == ESP_OK && u) s_next_id = u;
        size_t len = sizeof(s_wrong);
        nvs_get_str(h, "wrong", s_wrong, &len);
        if (nvs_get_u8(h, "rep", &v) == ESP_OK) s_cfg.repeat_offer = v;
        len = sizeof(s_repeat);
        nvs_get_str(h, "rep_text", s_repeat, &len);
        len = sizeof(s_cfg.replay_code);
        nvs_get_str(h, "replay", s_cfg.replay_code, &len);
        if (nvs_get_i16(h, "prog", &p) == ESP_OK) s_progress = p;
        nvs_get_i64(h, "ts", &s_progress_ts);
        nvs_close(h);
    }
    s_progress_up_s = uptime_s();   /* without a clock, the timeout counts from boot */
    load_clues();
    if (s_progress >= s_n) s_progress = s_n - 1;
    register_codes();
    ESP_LOGI(TAG, "%d clues, %s, progress %d", s_n, s_cfg.enabled ? "on" : "off", s_progress);
}

/* ---- settings and clues ---- */

void hunt_get_cfg(hunt_cfg_t *out) { lock(); *out = s_cfg; unlock(); }

esp_err_t hunt_set_cfg(const hunt_cfg_t *in, char *msg, size_t msg_len)
{
    hunt_cfg_t c = *in;
    hunt_cfg_t *cfg = &c;
    snprintf(msg, msg_len, "Saved");
    if (cfg->timeout_h > 24 * 30 || cfg->ring_delay_s > 3600) {
        snprintf(msg, msg_len, "Hours 0-720, seconds 0-3600");
        return ESP_ERR_INVALID_ARG;
    }
    dialplan_code_normalize(cfg->replay_code);
    lock();
    if (cfg->replay_code[0]) {
        const char *why = strcmp(cfg->replay_code, "0") == 0 ? "Use 2 to 10 digits"
                          : dialplan_code_problem(cfg->replay_code, DIALPLAN_OWNER_HUNT);
        for (int k = 0; !why && k < s_n; k++) {
            size_t a = strlen(cfg->replay_code), b = strlen(s_clue[k].c.code);
            if (b && strncmp(cfg->replay_code, s_clue[k].c.code, a < b ? a : b) == 0) why = "A clue uses that number";
        }
        if (why) {
            unlock();
            snprintf(msg, msg_len, "Replay number %s: %s", cfg->replay_code, why);
            return ESP_ERR_INVALID_STATE;
        }
    }
    bool turned_on = cfg->enabled && !s_cfg.enabled;
    s_cfg = *cfg;
    if (turned_on) { s_progress = -1; s_progress_ts = 0; s_last_heard = -1; save_progress(); }
    save_cfg();
    register_codes();
    unlock();
    activity_log("Scavenger hunt %s", cfg->enabled ? "on" : "off");
    return ESP_OK;
}

int hunt_count(void) { return s_n; }

bool hunt_clue(int i, hunt_clue_t *out)
{
    lock();
    bool ok = i >= 0 && i < s_n;
    if (ok) *out = s_clue[i].c;
    unlock();
    return ok;
}

bool hunt_clue_text(int i, char *out, size_t len)
{
    lock();
    bool ok = i >= 0 && i < s_n;
    if (ok) snprintf(out, len, "%s", s_clue[i].text);
    unlock();
    return ok;
}

static void clean_digits(char *s)
{
    dialplan_code_normalize(s);
}

esp_err_t hunt_set_clue(int i, const char *code, const char *ring, const char *text,
                        char *msg, size_t msg_len)
{
    char c[12], r[12], t[HUNT_TEXT_MAX];
    snprintf(c, sizeof(c), "%s", code ? code : "");
    snprintf(r, sizeof(r), "%s", ring ? ring : "");
    snprintf(t, sizeof(t), "%s", text ? text : "");
    clean_digits(c);
    clean_digits(r);
    for (char *p = t; *p; p++) if (*p == '\t' || *p == '\n' || *p == '\r') *p = ' ';
    if (!t[0]) { snprintf(msg, msg_len, "Type what the clue says"); return ESP_ERR_INVALID_ARG; }
    if (r[0]) {
        size_t rl = strlen(r);
        bool digits = rl >= 3 && rl <= 11;
        for (size_t k = 0; digits && k < rl; k++) digits = r[k] >= '0' && r[k] <= '9';
        if (!digits) { snprintf(msg, msg_len, "The phone to ring: its board-to-board number, 3 to 11 digits"); return ESP_ERR_INVALID_ARG; }
    }
    lock();
    if (i >= s_n || (i < 0 && s_n >= HUNT_CLUES_MAX)) {
        unlock();
        snprintf(msg, msg_len, i < 0 ? "A hunt holds %d clues" : "No such clue", HUNT_CLUES_MAX);
        return ESP_ERR_INVALID_ARG;
    }
    if (c[0]) {
        const char *why = dialplan_code_problem(c, DIALPLAN_OWNER_HUNT);
        for (int k = 0; !why && k < s_n; k++) {
            if (k == i || !s_clue[k].c.code[0]) continue;
            size_t a = strlen(c), b = strlen(s_clue[k].c.code);
            if (strncmp(c, s_clue[k].c.code, a < b ? a : b) == 0)
                why = a == b ? "Another clue already uses that number" : "Another clue's number starts the same way";
        }
        size_t rl = strlen(s_cfg.replay_code), cl = strlen(c);
        if (!why && rl && strncmp(c, s_cfg.replay_code, cl < rl ? cl : rl) == 0) why = "The replay number uses that";
        if (why) {
            unlock();
            snprintf(msg, msg_len, "%s: %s", c, why);
            return ESP_ERR_INVALID_STATE;
        }
    }
    char *nt = strdup(t);
    if (!nt) { unlock(); snprintf(msg, msg_len, "Out of memory"); return ESP_ERR_NO_MEM; }
    rec_t *rc;
    if (i < 0) {
        rc = &s_clue[s_n++];
        memset(rc, 0, sizeof(*rc));
        rc->c.id = s_next_id++;
        if (s_next_id == 0) s_next_id = 1;
    } else {
        rc = &s_clue[i];
        free(rc->text);
    }
    rc->text = nt;
    snprintf(rc->c.code, sizeof(rc->c.code), "%s", c);
    snprintf(rc->c.ring, sizeof(rc->c.ring), "%s", r);
    esp_err_t err = save_clues();
    save_cfg();   /* the id counter */
    register_codes();
    unlock();
    snprintf(msg, msg_len, err == ESP_OK ? "Saved" : "Couldn't save (storage full?)");
    return err;
}

esp_err_t hunt_delete_clue(int i)
{
    lock();
    if (i < 0 || i >= s_n) { unlock(); return ESP_ERR_NOT_FOUND; }
    char clip[24];
    hunt_clip_name(s_clue[i].c.id, clip, sizeof(clip));
    storage_delete(clip);
    free(s_clue[i].text);
    memmove(&s_clue[i], &s_clue[i + 1], (size_t)(s_n - i - 1) * sizeof(rec_t));
    s_n--;
    if (s_progress >= s_n) s_progress = s_n - 1;
    esp_err_t err = save_clues();
    register_codes();
    unlock();
    return err;
}

esp_err_t hunt_move_clue(int i, int dir)
{
    lock();
    int j = i + dir;
    if (i < 0 || i >= s_n || j < 0 || j >= s_n) { unlock(); return ESP_ERR_INVALID_ARG; }
    rec_t tmp = s_clue[i];
    s_clue[i] = s_clue[j];
    s_clue[j] = tmp;
    esp_err_t err = save_clues();
    register_codes();
    unlock();
    return err;
}

void hunt_wrong_text(char *out, size_t len) { lock(); snprintf(out, len, "%s", s_wrong); unlock(); }

void hunt_repeat_text(char *out, size_t len) { lock(); snprintf(out, len, "%s", s_repeat); unlock(); }

esp_err_t hunt_set_repeat_text(const char *text)
{
    lock();
    snprintf(s_repeat, sizeof(s_repeat), "%s", text && text[0] ? text : REPEAT_DEFAULT);
    for (char *p = s_repeat; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    save_cfg();
    unlock();
    return ESP_OK;
}

bool hunt_repeat_offered(void) { return s_cfg.repeat_offer; }

esp_err_t hunt_set_wrong_text(const char *text)
{
    lock();
    snprintf(s_wrong, sizeof(s_wrong), "%s", text ? text : "");
    for (char *p = s_wrong; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    if (!s_wrong[0]) storage_delete(WRONG_CLIP);
    save_cfg();
    unlock();
    return ESP_OK;
}

/* ---- progress ---- */

/* Back to the start if nothing new was found for timeout_h hours. Lock held. */
static void check_timeout(void)
{
    if (s_progress < 0 || s_cfg.timeout_h == 0) return;
    int64_t limit = (int64_t)s_cfg.timeout_h * 3600;
    bool old = clock_set() && s_progress_ts ? (int64_t)time(NULL) - s_progress_ts > limit
                                            : uptime_s() - s_progress_up_s > limit;
    if (!old) return;
    s_progress = -1;
    s_progress_ts = 0;
    save_progress();
    activity_log("Scavenger hunt: no new clue for %u hours, starting over", (unsigned)s_cfg.timeout_h);
}

static void note_progress(int idx)
{
    if (idx > s_progress) s_progress = idx;
    s_progress_ts = clock_set() ? (int64_t)time(NULL) : 0;
    s_progress_up_s = uptime_s();
    save_progress();
}

int hunt_progress(void)
{
    lock();
    check_timeout();
    int p = s_progress;
    unlock();
    return p;
}

int64_t hunt_progress_time(void) { return s_progress_ts; }

void hunt_reset(void)
{
    lock();
    s_progress = -1;
    s_progress_ts = 0;
    s_last_heard = -1;
    save_progress();
    unlock();
    activity_log("Scavenger hunt reset: back to the first clue");
}

void hunt_dialed(int idx, hunt_play_t *out)
{
    memset(out, 0, sizeof(*out));
    lock();
    check_timeout();
    if (!s_cfg.enabled) { unlock(); return; }
    if (idx == -1) {   /* the replay number: the last clue heard here */
        int last = s_last_heard;
        if (last >= 0 && last < s_n) hunt_clip_name(s_clue[last].c.id, out->clip, sizeof(out->clip));
        unlock();
        if (last >= 0) activity_log("Scavenger hunt: clue %d again", last + 1);
        return;
    }
    if (idx < 0 || idx >= s_n) { unlock(); return; }
    if (s_cfg.in_order && idx > s_progress + 1) {
        unlock();
        activity_log("Scavenger hunt: clue %d dialled too early (found so far: %d)", idx + 1, s_progress + 1);
        return;
    }
    hunt_clip_name(s_clue[idx].c.id, out->clip, sizeof(out->clip));
    s_last_heard = idx;
    note_progress(idx);
    if (s_clue[idx].c.ring[0] && idx + 1 < s_n) {
        snprintf(out->ring, sizeof(out->ring), "%s", s_clue[idx].c.ring);
        out->ring_clue = idx + 1;
        note_progress(idx + 1);   /* the ring delivers it: the next code may be dialled from there */
    }
    unlock();
    activity_log("Scavenger hunt: clue %d of %d", idx + 1, s_n);
}

bool hunt_wrong_clip(char *out, size_t len)
{
    lock();
    bool on = s_cfg.enabled && s_wrong[0];
    unlock();
    if (on) snprintf(out, len, "%s", WRONG_CLIP);
    return on;
}

/* ---- ringing ---- */

void hunt_set_ring_handler(hunt_ring_fn fn) { s_ring_fn = fn; }

#define TOKENS 4
typedef struct { char token[20]; char clip[32]; int64_t until_us; } token_t;
static token_t s_tok[TOKENS];
static portMUX_TYPE s_tok_lock = portMUX_INITIALIZER_UNLOCKED;

static void token_new(const char *clip, char *out, size_t len)
{
    snprintf(out, len, "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_tok_lock);
    int slot = 0;
    for (int i = 0; i < TOKENS; i++) if (s_tok[i].until_us < s_tok[slot].until_us) slot = i;
    snprintf(s_tok[slot].token, sizeof(s_tok[slot].token), "%s", out);
    snprintf(s_tok[slot].clip, sizeof(s_tok[slot].clip), "%s", clip);
    s_tok[slot].until_us = now + 15LL * 60 * 1000000;
    portEXIT_CRITICAL(&s_tok_lock);
}

bool hunt_token_clip(const char *token, char *clip, size_t len)
{
    bool ok = false;
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_tok_lock);
    for (int i = 0; i < TOKENS && !ok; i++) {
        if (s_tok[i].token[0] && now < s_tok[i].until_us && strcmp(s_tok[i].token, token) == 0) {
            snprintf(clip, len, "%s", s_tok[i].clip);
            ok = true;
        }
    }
    portEXIT_CRITICAL(&s_tok_lock);
    return ok;
}

typedef struct { char ip[16]; char number[12]; char token[20]; int delay_s; size_t size; bool repeat; } remote_t;

/* Sends the ring request to another board. */
static void ring_remote_task(void *arg)
{
    remote_t *rq = arg;
    char url[64], body[112];
    snprintf(url, sizeof(url), "http://%s/hunt_ring", rq->ip);
    int blen = snprintf(body, sizeof(body), "n=%s&d=%d&t=%s&s=%u&r=%d", rq->number, rq->delay_s, rq->token,
                        (unsigned)rq->size, rq->repeat ? 1 : 0);
    esp_http_client_config_t cfg = { .url = url, .method = HTTP_METHOD_POST, .timeout_ms = 8000 };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    int status = -1;
    if (c) {
        esp_http_client_set_header(c, "Content-Type", "application/x-www-form-urlencoded");
        if (esp_http_client_open(c, blen) == ESP_OK && esp_http_client_write(c, body, blen) == blen) {
            esp_http_client_fetch_headers(c);
            status = esp_http_client_get_status_code(c);
        }
        esp_http_client_cleanup(c);
    }
    if (status == 200) activity_log("Scavenger hunt: phone %s (%s) will ring", rq->number, rq->ip);
    else activity_log("Scavenger hunt: couldn't ask phone %s (%s) to ring (HTTP %d): does it run "
                      "firmware with the scavenger hunt?", rq->number, rq->ip, status);
    free(rq);
    vTaskDelete(NULL);
}

void hunt_ring(const char *number, int clue)
{
    char clip[32];
    lock();
    bool ok = clue >= 0 && clue < s_n;
    if (ok) hunt_clip_name(s_clue[clue].c.id, clip, sizeof(clip));
    int delay = s_cfg.ring_delay_s;
    bool repeat = s_cfg.repeat_offer;
    unlock();
    if (!ok) return;
    for (int line = 0; line < 2; line++) {
        if (strcmp(homecall_number(line), number) == 0) {   /* one of this board's own lines */
            if (s_ring_fn) s_ring_fn(line, clip, delay, repeat);
            return;
        }
    }
    remote_t *rq = calloc(1, sizeof(*rq));
    char name[32];
    if (!rq || !homecall_lookup(number, rq->ip, sizeof(rq->ip), name, sizeof(name))) {
        activity_log("Scavenger hunt: can't ring %s: no board with that number is on the network", number);
        free(rq);
        return;
    }
    if (storage_where(clip, &rq->size) == STORAGE_WHERE_NONE || rq->size <= 44) {
        activity_log("Scavenger hunt: can't ring %s: clue %d has no audio yet", number, clue + 1);
        free(rq);
        return;
    }
    snprintf(rq->number, sizeof(rq->number), "%s", number);
    rq->delay_s = delay;
    rq->repeat = repeat;
    token_new(clip, rq->token, sizeof(rq->token));
    if (xTaskCreate(ring_remote_task, "hunt_ring", 4096, rq, tskIDLE_PRIORITY + 2, NULL) != pdPASS) free(rq);
}

typedef struct { char ip[16]; char token[20]; int line; int delay_s; size_t size; bool repeat; } fetch_t;

/* Fetches the clue from the board that asked, then rings. */
static void fetch_task(void *arg)
{
    fetch_t *f = arg;
    char url[80];
    snprintf(url, sizeof(url), "http://%s/hunt_audio?t=%s", f->ip, f->token);
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 10000, .buffer_size = 1024 };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    bool ok = false;
    size_t got = 0;
    if (c && esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        size_t len = f->size;   /* sent chunked: the size came with the ring request */
        if (esp_http_client_get_status_code(c) == 200 && len > 44 && len < 2 * 1024 * 1024) {
            storage_writer_t w;
            char *chunk = malloc(1024);
            ok = chunk && storage_write_begin_local(HUNT_RX_CLIP, (size_t)len, &w) == ESP_OK;
            if (ok) {
                int n;
                while ((n = esp_http_client_read(c, chunk, 1024)) > 0) {
                    if (storage_write_chunk(&w, chunk, (size_t)n) != ESP_OK) { ok = false; break; }
                    got += (size_t)n;
                }
                if (ok && got == (size_t)len) storage_write_end(&w);
                else { storage_write_abort(&w); ok = false; }
            }
            free(chunk);
        }
    }
    if (c) esp_http_client_cleanup(c);
    if (ok && s_ring_fn) s_ring_fn(f->line, HUNT_RX_CLIP, f->delay_s, f->repeat);
    else if (!ok) activity_log("Scavenger hunt: couldn't fetch the clue from %s", f->ip);
    free(f);
    vTaskDelete(NULL);
}

esp_err_t hunt_accept_ring(const char *src_ip, const char *token, const char *number, int delay_s,
                           size_t size, bool repeat)
{
    int line = -1;
    for (int l = 0; l < 2 && line < 0; l++) if (strcmp(homecall_number(l), number) == 0) line = l;
    if (line < 0) return ESP_ERR_NOT_FOUND;
    fetch_t *f = calloc(1, sizeof(*f));
    if (!f) return ESP_ERR_NO_MEM;
    snprintf(f->ip, sizeof(f->ip), "%s", src_ip);
    snprintf(f->token, sizeof(f->token), "%s", token);
    f->line = line;
    f->size = size;
    f->repeat = repeat;
    f->delay_s = delay_s < 0 ? 0 : delay_s > 3600 ? 3600 : delay_s;
    if (xTaskCreate(fetch_task, "hunt_fetch", 4096, f, tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        free(f);
        return ESP_ERR_NO_MEM;
    }
    activity_log("Scavenger hunt: %s asked line %d to ring", src_ip, line);
    return ESP_OK;
}

/* ---- making audio ---- */

static bool speak_item(int i, char *name, size_t name_len, char *text, size_t text_len, void *ctx)
{
    (void)ctx;
    if (i == 0) {   /* the wrong-number message first */
        hunt_wrong_text(text, text_len);
        snprintf(name, name_len, "%s", WRONG_CLIP);
        return text[0] != '\0';
    }
    hunt_clue_t c;
    if (!hunt_clue(i - 1, &c) || !hunt_clue_text(i - 1, text, text_len)) return false;
    if (hunt_repeat_offered()) {   /* the clue's audio ends with "To hear that again, dial 2." */
        char rep[WRONG_MAX];
        hunt_repeat_text(rep, sizeof(rep));
        size_t l = strlen(text);
        if (l + 2 < text_len) snprintf(text + l, text_len - l, " %s", rep);
    }
    hunt_clip_name(c.id, name, name_len);
    return true;
}

esp_err_t hunt_speak(void)
{
    return speech_start("the scavenger hunt", s_n + 1, speak_item, NULL);
}

int hunt_missing_audio(void)
{
    int missing = 0;
    char name[32], text[SPEECH_TEXT_MAX];
    for (int i = 0; i <= s_n; i++)
        if (speak_item(i, name, sizeof(name), text, sizeof(text), NULL) && !speech_is_current(name, text)) missing++;
    return missing;
}
