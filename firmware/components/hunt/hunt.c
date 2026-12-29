#include "hunt.h"
#include "dialplan.h"
#include "storage.h"
#include "speech.h"
#include "homecall.h"
#include "activity.h"
#include "board.h"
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
#include <ctype.h>

static const char *TAG = "hunt";

#define NVS_NS     "hunt"
#define FILE_NAME  ".hunt.txt"
#define WRONG_CLIP "hunt_wrong.wav"
#define WRONG_MAX  200
#define FORMAT     4          /* NVS "fmt": the steps file's layout (see load_clues()) */
#define RIGHT_DEFAULT "Correct."

typedef struct {
    hunt_clue_t c;
    char       *text;
    char       *right;   /* a question's "when right" text; NULL = none */
} rec_t;

static void rec_free(rec_t *r) { free(r->text); free(r->right); r->text = r->right = NULL; }

/* The steps: HUNT_CLUES_MAX slots, allocated only while the hunt has any (clues_room()), so a board
 * without a hunt doesn't give up the ~1.5 KB. Every s_clue[i] below has i < s_n, which implies it's there. */
static rec_t            *s_clue;
static int               s_n;
static uint16_t          s_next_id = 1;
static hunt_cfg_t        s_cfg = { .enabled = false, .in_order = true, .timeout_h = 24, .ring_delay_s = 30,
                                   .repeat_offer = true };
static char              s_wrong[WRONG_MAX];
#define REPEAT_DEFAULT   "To hear that again, dial 2."
static char              s_repeat[WRONG_MAX] = REPEAT_DEFAULT;
static int               s_last_heard = -1;  /* the last step played on this board (replay code) */
static int               s_progress = -1;    /* the furthest step finished */
static int64_t           s_progress_ts;      /* time(NULL), or 0 while the clock isn't set */
static int64_t           s_progress_up_s;    /* uptime of the last progress, for a clock that isn't set */
static SemaphoreHandle_t s_mu;
static hunt_ring_fn      s_ring_fn;

/* Sharing one hunt between phones (hunt.h, "Several phones"). */
static bool              s_follower;          /* the hunt came from another board */
static char              s_owner_ip[16];
static char              s_owner_num[12];
static char              s_owner_name[32];
static uint32_t          s_hid;               /* the hunt's id: progress messages carry it */
static uint32_t          s_epoch;             /* bumped by each "start over": newer wins */
static bool              s_dirty;             /* owner: changed since it was last sent */
static hunt_peer_t      *s_peer;              /* owner: what each phone said about the last send (HUNT_PEERS_MAX,
                                                 * allocated at the first send, ~1.2 KB) */
static int               s_npeer;

static void lock(void)   { xSemaphoreTake(s_mu, portMAX_DELAY); }

/* Make sure the step table exists before a step is added; false when there's no memory for it. */
static bool clues_room(void)
{
    if (!s_clue) s_clue = calloc(HUNT_CLUES_MAX, sizeof(rec_t));
    return s_clue != NULL;
}

/* Give the step table back once the hunt has no steps. */
static void clues_trim(void)
{
    if (s_n == 0 && s_clue) { free(s_clue); s_clue = NULL; }
}
static void unlock(void) { xSemaphoreGive(s_mu); }

static bool    clock_set(void) { return time(NULL) > 1700000000; }
static int64_t uptime_s(void)  { return esp_timer_get_time() / 1000000; }

void hunt_clip_name(uint16_t id, char *out, size_t len)       { snprintf(out, len, "hunt_%u.wav", (unsigned)id); }
void hunt_right_clip_name(uint16_t id, char *out, size_t len) { snprintf(out, len, "hunt_%uc.wav", (unsigned)id); }

static void delete_clips(uint16_t id)
{
    char clip[24];
    hunt_clip_name(id, clip, sizeof(clip));
    storage_delete(clip);
    hunt_right_clip_name(id, clip, sizeof(clip));
    storage_delete(clip);
    snprintf(clip, sizeof(clip), "hunt_%ur.wav", (unsigned)id);   /* left by an older layout */
    storage_delete(clip);
}

static int rings_of(const hunt_clue_t *c) { return c->rings >= 1 && c->rings <= HUNT_RINGS_MAX ? c->rings : HUNT_RINGS_DEFAULT; }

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
    nvs_set_u8(h, "fol", s_follower);
    nvs_set_str(h, "own_ip", s_owner_ip);
    nvs_set_str(h, "own_num", s_owner_num);
    nvs_set_str(h, "own_name", s_owner_name);
    nvs_set_u32(h, "hid", s_hid);
    nvs_set_u8(h, "dirty", s_dirty);
    nvs_set_u8(h, "fmt", FORMAT);
    nvs_commit(h);
    nvs_close(h);
}

static void save_progress(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i16(h, "prog", (int16_t)s_progress);
    nvs_set_i64(h, "ts", s_progress_ts);
    nvs_set_u32(h, "epoch", s_epoch);
    nvs_commit(h);
    nvs_close(h);
}

#define ROW_MAX (2 * HUNT_TEXT_MAX + 96)

/* How a step starts, as stored and sent: 0 dial, 1 ring, 2 follow. */
#define START_OF(c) ((c).follow ? 2 : (c).ring ? 1 : 0)
static void set_start(hunt_clue_t *c, int v) { c->ring = v == 1; c->follow = v == 2; }

/* One row per step: id phone ring code delay rings answer text right */
static esp_err_t save_clues(void)
{
    size_t total = 0;
    char *row = malloc(ROW_MAX);
    if (!row) return ESP_ERR_NO_MEM;
#define ROW_ARGS(i) (unsigned)s_clue[i].c.id, s_clue[i].c.phone, START_OF(s_clue[i].c), s_clue[i].c.code, \
                    (unsigned)s_clue[i].c.delay_s, (unsigned)s_clue[i].c.rings, s_clue[i].c.answer, s_clue[i].text, \
                    s_clue[i].right ? s_clue[i].right : ""
    for (int i = 0; i < s_n; i++)
        total += (size_t)snprintf(row, ROW_MAX, "%u\t%s\t%d\t%s\t%u\t%u\t%s\t%s\t%s\n", ROW_ARGS(i));
    if (total == 0) { free(row); storage_delete(FILE_NAME); return ESP_OK; }
    storage_writer_t w;
    esp_err_t err = storage_write_begin_local(FILE_NAME, total, &w);
    for (int i = 0; err == ESP_OK && i < s_n; i++) {
        int n = snprintf(row, ROW_MAX, "%u\t%s\t%d\t%s\t%u\t%u\t%s\t%s\t%s\n", ROW_ARGS(i));
        err = storage_write_chunk(&w, row, (size_t)n);
    }
#undef ROW_ARGS
    free(row);
    if (err == ESP_OK) err = storage_write_end(&w);
    else storage_write_abort(&w);
    return err;
}

static bool my_number(const char *num)
{
    return num[0] && (strcmp(homecall_number(0), num) == 0 || strcmp(homecall_number(1), num) == 0);
}

/* Is this phone `where` ("" = the hunt's own board, "*" = every phone, or a number)? */
static bool is_here(const char *where)
{
    if (!where[0]) return !s_follower;
    return strcmp(where, "*") == 0 || my_number(where);
}

bool hunt_clue_here(int i)
{
    lock();
    bool h = i >= 0 && i < s_n && is_here(s_clue[i].c.phone);
    unlock();
    return h;
}

/* The hunt's numbers are live only while it's on, and only the ones dialled here. */
static void register_codes(void)
{
    dialplan_extra_t x[HUNT_CLUES_MAX + 1];
    size_t n = 0;
    for (int i = 0; s_cfg.enabled && i < s_n; i++) {
        if (s_clue[i].c.ring || s_clue[i].c.follow || !s_clue[i].c.code[0] || !is_here(s_clue[i].c.phone)) continue;
        memset(&x[n], 0, sizeof(x[n]));
        snprintf(x[n].code, sizeof(x[n].code), "%s", s_clue[i].c.code);
        x[n].kind = ACT_HUNT;
        x[n].arg = i;
        n++;
    }
    if (s_cfg.enabled && s_cfg.replay_code[0] && n < HUNT_CLUES_MAX + 1) {
        memset(&x[n], 0, sizeof(x[n]));
        snprintf(x[n].code, sizeof(x[n].code), "%s", s_cfg.replay_code);
        x[n].kind = ACT_HUNT;
        x[n].arg = -1;
        n++;
    }
    dialplan_set_extras(DIALPLAN_OWNER_HUNT, x, n);
}

/* ---- loading, and hunts saved by older firmware ----
 * Format 3 (2026-12-12): each step had an answer (dialled at "at", "@" = where
 * it was heard), an optional phone it rang, and the hunt one start number.
 * Formats 0-2: each clue had a number that played it and an optional phone it
 * then rang with a second message (before format 2: with the next clue). */

typedef struct {
    uint16_t id, delay;
    uint8_t  rings;
    char     code[12], at[12], ring[12];
    char    *text;
} v3_t;

static const char *v3_place(const v3_t *r, int i, const char *start_at);

static const char *v3_answer_place(const v3_t *r, int i, const char *start_at)
{
    return strcmp(r[i].at, "@") == 0 ? v3_place(r, i, start_at) : r[i].at;
}

static const char *v3_place(const v3_t *r, int i, const char *start_at)
{
    for (; i >= 0; i--) {
        if (i > 0 && r[i].ring[0]) return r[i].ring;
        if (i == 0) return start_at;
        if (r[i - 1].code[0]) return v3_answer_place(r, i - 1, start_at);
    }
    return "";
}

/* Format 3 steps -> steps. A step reached by the answer before it starts by
 * dialling that answer on its phone; one that rang still rings; an answer
 * followed by a ring becomes a question. */
static void v3_convert(v3_t *v, int m, const char *start_code, const char *start_at)
{
    s_n = 0;
    bool room = clues_room();   /* without it, the texts are freed below */
    for (int i = 0; room && i < m && s_n < HUNT_CLUES_MAX; i++) {
        rec_t *r = &s_clue[s_n++];
        memset(r, 0, sizeof(*r));
        r->c.id = v[i].id;
        r->c.delay_s = v[i].delay;
        r->c.rings = v[i].rings;
        r->text = v[i].text;
        v[i].text = NULL;
        const char *ph = v3_place(v, i, start_at);
        snprintf(r->c.phone, sizeof(r->c.phone), "%s", strcmp(ph, "*") == 0 ? "" : ph);
        if (i > 0 && v[i].ring[0]) {
            r->c.ring = true;
            if (v[i - 1].code[0]) {   /* the answer before was asked for in the call: a question */
                rec_t *q = &s_clue[s_n - 2];
                snprintf(q->c.answer, sizeof(q->c.answer), "%s", v[i - 1].code);
                q->right = strdup(RIGHT_DEFAULT);
            }
        } else {
            snprintf(r->c.code, sizeof(r->c.code), "%s", i == 0 ? start_code : v[i - 1].code);
        }
    }
    for (int i = 0; i < m; i++) free(v[i].text);
    if (!room) {   /* keep the old file as it is: it's converted at a later start */
        ESP_LOGE(TAG, "no memory to convert the hunt's %d steps", m);
        return;
    }
    save_clues();
    ESP_LOGI(TAG, "converted the hunt into %d steps", s_n);
}

/* Formats 0-2 -> format 3 (in place in v; returns the count). */
static int v2_to_v3(v3_t *v, char **rtext, char (*oring)[12], int m, int fmt, char *start_code, char *start_at)
{
    if (fmt < 2) {   /* the ring played the next clue: make that the ring message */
        for (int k = 0; k + 1 < m; k++) {
            if (!oring[k][0] || rtext[k]) continue;
            rtext[k] = strdup(v[k + 1].text);
            if (v[k + 1].code[0]) continue;
            delete_clips(v[k + 1].id);
            free(v[k + 1].text);
            memmove(&v[k + 1], &v[k + 2], (size_t)(m - k - 2) * sizeof(v3_t));
            memmove(&rtext[k + 1], &rtext[k + 2], (size_t)(m - k - 2) * sizeof(char *));
            memmove(&oring[k + 1], &oring[k + 2], (size_t)(m - k - 2) * sizeof(oring[0]));
            m--;
        }
    }
    if (m > 0) { strcpy(start_code, v[0].code); strcpy(start_at, v[0].at); }
    /* Old: clue k = (code k at k) -> text k, then optionally ring oring k with rtext k.
     * v3: step = text, answer = the next thing's number. */
    v3_t *out = calloc(HUNT_CLUES_MAX, sizeof(v3_t));
    int n = 0;
    if (!out) return 0;
    for (int k = 0; k < m && n < HUNT_CLUES_MAX; k++) {
        out[n] = (v3_t){ .id = v[k].id, .delay = HUNT_DELAY_DEFAULT, .text = v[k].text };
        n++;
        if (oring[k][0] && rtext[k] && n < HUNT_CLUES_MAX) {
            out[n] = (v3_t){ .id = s_next_id++, .delay = v[k].delay, .text = rtext[k] };
            snprintf(out[n].ring, sizeof(out[n].ring), "%s", oring[k]);
            rtext[k] = NULL;
            n++;
        }
        if (k + 1 < m) {
            snprintf(out[n - 1].code, sizeof(out[n - 1].code), "%s", v[k + 1].code);
            snprintf(out[n - 1].at, sizeof(out[n - 1].at), "%s", v[k + 1].at);
        }
        free(rtext[k]);
    }
    memcpy(v, out, sizeof(v3_t) * (size_t)n);
    free(out);
    return n;
}

static void load_clues(int fmt, const char *start_code_in, const char *start_at_in)
{
    storage_reader_t r;
    if (storage_read_open(FILE_NAME, &r) != ESP_OK) return;
    char chunk[256];
    char *line = malloc(ROW_MAX);
    bool old = fmt < FORMAT;
    v3_t *v = old ? calloc(HUNT_CLUES_MAX, sizeof(v3_t)) : NULL;
    char **rtext = old ? calloc(HUNT_CLUES_MAX, sizeof(char *)) : NULL;
    char (*oring)[12] = old ? calloc(HUNT_CLUES_MAX, 12) : NULL;
    if (!line || (old && (!v || !rtext || !oring))) {
        free(line); free(v); free(rtext); free(oring);
        storage_read_close(&r);
        return;
    }
    int m = 0;
    size_t ll = 0, n;
    while ((n = storage_read_chunk(&r, chunk, sizeof(chunk))) > 0) {
        for (size_t i = 0; i < n; i++) {
            if (chunk[i] != '\n') { if (ll < ROW_MAX - 1) line[ll++] = chunk[i]; continue; }
            line[ll] = '\0';
            ll = 0;
            char *f[9] = { line };
            int nf = 1;
            for (char *p = line; *p && nf < 9; p++) if (*p == '\t') { *p = '\0'; f[nf++] = p + 1; }
            long id = strtol(f[0], NULL, 10);
            if (nf < 4 || id <= 0 || id > 65535) continue;
            if (id >= s_next_id) s_next_id = (uint16_t)(id + 1);
            if (!old) {
                /* id phone ring code delay rings answer text right */
                if (nf < 9 || s_n >= HUNT_CLUES_MAX || !clues_room()) continue;
                rec_t *c = &s_clue[s_n];
                memset(c, 0, sizeof(*c));
                c->c.id = (uint16_t)id;
                snprintf(c->c.phone, sizeof(c->c.phone), "%s", f[1]);
                set_start(&c->c, atoi(f[2]));
                snprintf(c->c.code, sizeof(c->c.code), "%s", f[3]);
                c->c.delay_s = (uint16_t)strtoul(f[4], NULL, 10);
                c->c.rings = (uint8_t)strtoul(f[5], NULL, 10);
                snprintf(c->c.answer, sizeof(c->c.answer), "%s", f[6]);
                c->text = strndup(f[7], HUNT_TEXT_MAX - 1);
                if (f[8][0]) c->right = strndup(f[8], HUNT_TEXT_MAX - 1);
                if (c->text) s_n++;
                else free(c->right);
                continue;
            }
            if (m >= HUNT_CLUES_MAX) continue;
            v3_t *o = &v[m];
            memset(o, 0, sizeof(*o));
            o->id = (uint16_t)id;
            o->delay = HUNT_DELAY_DEFAULT;
            if (fmt == 3) {
                /* id code at ring delay rings text */
                if (nf < 7) continue;
                snprintf(o->code, sizeof(o->code), "%s", f[1]);
                snprintf(o->at, sizeof(o->at), "%s", f[2]);
                snprintf(o->ring, sizeof(o->ring), "%s", f[3]);
                o->delay = (uint16_t)strtoul(f[4], NULL, 10);
                o->rings = (uint8_t)strtoul(f[5], NULL, 10);
                o->text = strndup(f[6], HUNT_TEXT_MAX - 1);
            } else {
                /* id code ring [at [delay]] text [rtext] */
                snprintf(o->code, sizeof(o->code), "%s", f[1]);
                snprintf(oring[m], 12, "%s", f[2]);
                if (nf >= 5) snprintf(o->at, sizeof(o->at), "%s", f[3]);
                o->delay = nf >= 6 ? (uint16_t)strtoul(f[4], NULL, 10) : HUNT_DELAY_DEFAULT;
                o->text = strndup(f[nf == 7 ? 5 : nf - 1], HUNT_TEXT_MAX - 1);
                if (nf == 7 && f[6][0]) rtext[m] = strndup(f[6], HUNT_TEXT_MAX - 1);
            }
            if (o->text) m++;
        }
    }
    free(line);
    storage_read_close(&r);
    if (old) {
        char sc[12], sa[12];
        snprintf(sc, sizeof(sc), "%s", start_code_in);
        snprintf(sa, sizeof(sa), "%s", start_at_in);
        if (fmt < 3) m = v2_to_v3(v, rtext, oring, m, fmt, sc, sa);
        else for (int k = 0; k < HUNT_CLUES_MAX; k++) free(rtext[k]);
        v3_convert(v, m, sc, sa);
        free(v); free(rtext); free(oring);
    }
}

void hunt_init(void)
{
    s_mu = xSemaphoreCreateMutex();
    nvs_handle_t h;
    uint8_t fmt = 0;
    char start_code[12] = "0", start_at[12] = "";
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
        len = sizeof(start_code); nvs_get_str(h, "start", start_code, &len);   /* format 3 */
        len = sizeof(start_at);   nvs_get_str(h, "start_at", start_at, &len);
        if (nvs_get_i16(h, "prog", &p) == ESP_OK) s_progress = p;
        nvs_get_i64(h, "ts", &s_progress_ts);
        if (nvs_get_u8(h, "fol", &v) == ESP_OK) s_follower = v;
        if (nvs_get_u8(h, "dirty", &v) == ESP_OK) s_dirty = v;
        len = sizeof(s_owner_ip);   nvs_get_str(h, "own_ip", s_owner_ip, &len);
        len = sizeof(s_owner_num);  nvs_get_str(h, "own_num", s_owner_num, &len);
        len = sizeof(s_owner_name); nvs_get_str(h, "own_name", s_owner_name, &len);
        nvs_get_u32(h, "hid", &s_hid);
        nvs_get_u32(h, "epoch", &s_epoch);
        nvs_get_u8(h, "fmt", &fmt);
        nvs_close(h);
    }
    s_progress_up_s = uptime_s();   /* without a clock, the timeout counts from boot */
    if (fmt < FORMAT && s_follower) {
        /* A hunt sent from another board in an older layout: forget it, it comes again with the next send. */
        storage_delete(FILE_NAME);
    } else {
        load_clues(fmt, start_code, start_at);
    }
    if (fmt < FORMAT) { s_progress = -1; if (!s_follower) s_dirty = true; save_progress(); save_cfg(); }
    if (s_progress >= s_n) s_progress = s_n - 1;
    register_codes();
    ESP_LOGI(TAG, "%d steps, %s, progress %d", s_n, s_cfg.enabled ? "on" : "off", s_progress);
}

static void broadcast_progress(void);   /* below: tells the other phones in the hunt */

/* ---- settings and steps ---- */

void hunt_get_cfg(hunt_cfg_t *out) { lock(); *out = s_cfg; unlock(); }

/* A hunt number's trouble (NULL: fine). skip = the step it belongs to (-1: none). Lock held. */
static const char *code_trouble(const char *c, int skip, bool replay)
{
    const char *why = strcmp(c, "0") == 0 ? NULL : dialplan_code_problem(c, DIALPLAN_OWNER_HUNT);
    for (int k = 0; !why && k < s_n; k++)
        if (k != skip && !s_clue[k].c.ring && !s_clue[k].c.follow && strcmp(c, s_clue[k].c.code) == 0) why = "Another step starts with that number";
    if (!why && !replay && strcmp(c, s_cfg.replay_code) == 0) why = "The replay number is that";
    return why;
}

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
                          : code_trouble(cfg->replay_code, -1, true);
        if (why) {
            unlock();
            snprintf(msg, msg_len, "Replay number %s: %s", cfg->replay_code, why);
            return ESP_ERR_INVALID_STATE;
        }
    }
    bool turned_on = cfg->enabled && !s_cfg.enabled;
    bool switched = cfg->enabled != s_cfg.enabled;
    bool changed = memcmp(cfg, &s_cfg, sizeof(*cfg)) != 0;
    s_cfg = *cfg;
    if (turned_on) { s_progress = -1; s_progress_ts = 0; s_last_heard = -1; s_epoch++; save_progress(); }
    if (changed && !s_follower) s_dirty = true;
    save_cfg();
    register_codes();
    if (switched) broadcast_progress();   /* on/off reaches the other phones without a send */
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

bool hunt_clue_right(int i, char *out, size_t len)
{
    lock();
    bool ok = i >= 0 && i < s_n && s_clue[i].right;
    snprintf(out, len, "%s", ok ? s_clue[i].right : "");
    unlock();
    return ok;
}

static bool valid_number(const char *r)
{
    size_t rl = strlen(r);
    bool digits = rl >= 3 && rl <= 11;
    for (size_t k = 0; digits && k < rl; k++) digits = r[k] >= '0' && r[k] <= '9';
    return digits;
}

/* After a delete or move. The first step starts with its number (it keeps the
 * one it had, or is left without one to fill in); a step that follows in the
 * same call but now comes after another phone's step rings instead. Lock held. */
static void fix_starts(void)
{
    if (s_n > 0) { s_clue[0].c.ring = false; s_clue[0].c.follow = false; }
    for (int i = 1; i < s_n; i++)
        if (s_clue[i].c.follow && strcmp(s_clue[i].c.phone, s_clue[i - 1].c.phone) != 0) set_start(&s_clue[i].c, 1);
}

esp_err_t hunt_set_clue(int i, const char *phone, int start, const char *code, int delay_s, int rings,
                        const char *text, const char *answer, const char *right, char *msg, size_t msg_len)
{
    char ph[12], c[12], a[12], t[HUNT_TEXT_MAX], rt[HUNT_TEXT_MAX];
    snprintf(ph, sizeof(ph), "%s", phone ? phone : "");
    snprintf(c, sizeof(c), "%s", code ? code : "");
    snprintf(a, sizeof(a), "%s", answer ? answer : "");
    snprintf(t, sizeof(t), "%s", text ? text : "");
    snprintf(rt, sizeof(rt), "%s", right ? right : "");
    dialplan_code_normalize(ph);
    dialplan_code_normalize(c);
    dialplan_code_normalize(a);
    if (ph[0] && !valid_number(ph)) { snprintf(msg, msg_len, "The phone: its board-to-board number, 3 to 11 digits"); return ESP_ERR_INVALID_ARG; }
    if (my_number(ph)) ph[0] = '\0';   /* this phone */
    for (char *p = t; *p; p++) if (*p == '\t' || *p == '\n' || *p == '\r') *p = ' ';
    for (char *p = rt; *p; p++) if (*p == '\t' || *p == '\n' || *p == '\r') *p = ' ';
    if (!t[0]) { snprintf(msg, msg_len, "Type what the phone says in this step"); return ESP_ERR_INVALID_ARG; }
    for (const char *p = a; *p; p++)
        if (*p < '0' || *p > '9') { snprintf(msg, msg_len, "The answer: digits only"); return ESP_ERR_INVALID_ARG; }
    if (rings < 1 || rings > HUNT_RINGS_MAX) rings = HUNT_RINGS_DEFAULT;
    lock();
    if (s_follower) {
        unlock();
        snprintf(msg, msg_len, "This hunt is set up on %s: change it there", s_owner_name);
        return ESP_ERR_INVALID_STATE;
    }
    if (i >= s_n || (i < 0 && s_n >= HUNT_CLUES_MAX)) {
        unlock();
        snprintf(msg, msg_len, i < 0 ? "A hunt holds %d steps" : "No such step", HUNT_CLUES_MAX);
        return ESP_ERR_INVALID_ARG;
    }
    int pos = i < 0 ? s_n : i;
    if (pos == 0) start = HUNT_START_DIAL;   /* the first step starts with a number */
    if (start == HUNT_START_FOLLOW && strcmp(s_clue[pos - 1].c.phone, ph) != 0) {
        unlock();
        snprintf(msg, msg_len, "Only a step on the same phone as step %d can follow it in the same call", pos);
        return ESP_ERR_INVALID_STATE;
    }
    if (start != HUNT_START_DIAL) {
        c[0] = '\0';
    } else {
        if (!c[0]) { unlock(); snprintf(msg, msg_len, "Type the number that starts this step (0 takes over the operator)"); return ESP_ERR_INVALID_ARG; }
        const char *why = code_trouble(c, i, false);
        if (why) {
            unlock();
            snprintf(msg, msg_len, "%s: %s", c, why);
            return ESP_ERR_INVALID_STATE;
        }
    }
    char *nt = strdup(t), *nr = a[0] ? strdup(rt[0] ? rt : RIGHT_DEFAULT) : NULL;
    if (!nt || (a[0] && !nr)) { free(nt); free(nr); unlock(); snprintf(msg, msg_len, "Out of memory"); return ESP_ERR_NO_MEM; }
    rec_t *rc;
    if (i < 0 && !clues_room()) {
        free(nt); free(nr); unlock(); snprintf(msg, msg_len, "Out of memory"); return ESP_ERR_NO_MEM;
    }
    if (i < 0) {
        rc = &s_clue[s_n++];
        memset(rc, 0, sizeof(*rc));
        rc->c.id = s_next_id++;
        if (s_next_id == 0) s_next_id = 1;
    } else {
        rc = &s_clue[i];
        rec_free(rc);
    }
    rc->text = nt;
    rc->right = nr;
    if (!nr) { char clip[24]; hunt_right_clip_name(rc->c.id, clip, sizeof(clip)); storage_delete(clip); }
    snprintf(rc->c.phone, sizeof(rc->c.phone), "%s", ph);
    set_start(&rc->c, start);
    snprintf(rc->c.code, sizeof(rc->c.code), "%s", c);
    snprintf(rc->c.answer, sizeof(rc->c.answer), "%s", a);
    rc->c.delay_s = delay_s < 0 || delay_s > HUNT_DELAY_MAX ? HUNT_DELAY_DEFAULT : (uint16_t)delay_s;
    rc->c.rings = (uint8_t)rings;
    s_dirty = true;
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
    delete_clips(s_clue[i].c.id);
    rec_free(&s_clue[i]);
    memmove(&s_clue[i], &s_clue[i + 1], (size_t)(s_n - i - 1) * sizeof(rec_t));
    s_n--;
    clues_trim();
    fix_starts();
    if (s_progress >= s_n) s_progress = s_n - 1;
    s_dirty = true;
    save_cfg();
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
    fix_starts();
    s_dirty = true;
    save_cfg();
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
    for (char *p = s_repeat; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    if (!s_follower) s_dirty = true;
    save_cfg();
    unlock();
    return ESP_OK;
}

bool hunt_repeat_offered(void) { return s_cfg.repeat_offer; }

esp_err_t hunt_set_wrong_text(const char *text)
{
    lock();
    snprintf(s_wrong, sizeof(s_wrong), "%s", text ? text : "");
    for (char *p = s_wrong; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    if (!s_wrong[0]) storage_delete(WRONG_CLIP);
    if (!s_follower) s_dirty = true;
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
    activity_log("Scavenger hunt: no new step for %u hours, starting over", (unsigned)s_cfg.timeout_h);
}

static void note_progress(int idx)
{
    if (idx > s_progress) s_progress = idx;
    s_progress_ts = clock_set() ? (int64_t)time(NULL) : 0;
    s_progress_up_s = uptime_s();
    save_progress();
    broadcast_progress();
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
    s_epoch++;
    save_progress();
    broadcast_progress();
    unlock();
    activity_log("Scavenger hunt reset: back to the first step");
}

/* How long a clip plays, in whole seconds (rounded up), from its WAV header. */
static int clip_seconds(const char *clip)
{
    storage_reader_t r;
    size_t size = 0;
    if (storage_where(clip, &size) == STORAGE_WHERE_NONE || storage_read_open(clip, &r) != ESP_OK) return 0;
    uint8_t h[32];
    size_t got = storage_read_chunk(&r, h, sizeof(h));
    storage_read_close(&r);
    if (got < 32 || memcmp(h, "RIFF", 4) != 0) return 0;
    uint32_t rate = (uint32_t)h[28] | (uint32_t)h[29] << 8 | (uint32_t)h[30] << 16 | (uint32_t)h[31] << 24;
    return rate ? (int)((size + rate - 1) / rate) : 0;
}

/* Whether the step after i follows it in the same call (then i's audio has no repeat sentence). */
static bool chained(int i) { return i + 1 < s_n && s_clue[i + 1].c.follow; }

/* The first step of the run of same-call steps that i belongs to. */
static int chain_head(int i)
{
    while (i > 0 && s_clue[i].c.follow) i--;
    return i;
}

static int delay_of(int i)
{
    return s_clue[i].c.delay_s != HUNT_DELAY_DEFAULT ? s_clue[i].c.delay_s : HUNT_RING_WAIT_DEFAULT;
}

static bool clip_exists(const char *clip)
{
    size_t sz = 0;
    return storage_where(clip, &sz) != STORAGE_WHERE_NONE && sz > 44;
}

/* Step i has just finished, `last_clip` being the last thing it said: the first
 * time, that's progress, and if the next step rings, it rings once that has
 * been spoken. Lock held; fills out->ring. */
static void finished(int i, const char *last_clip, hunt_play_t *out)
{
    if (i <= s_progress) return;   /* heard again: the next step is already under way */
    note_progress(i);
    if (i + 1 >= s_n) { activity_log("Scavenger hunt: the last step is done"); return; }
    if (s_clue[i + 1].c.follow) { out->next = i + 1; return; }   /* straight on, in this call */
    if (!s_clue[i + 1].c.ring) return;   /* the next one starts with its number */
    snprintf(out->ring, sizeof(out->ring), "%s", s_clue[i + 1].c.phone[0] ? s_clue[i + 1].c.phone
                                                  : (homecall_number(0)[0] ? homecall_number(0) : homecall_number(1)));
    if (!s_clue[i + 1].c.phone[0] && s_follower) snprintf(out->ring, sizeof(out->ring), "%s", s_owner_num);
    out->ring_clue = i + 1;
    out->ring_delay_s = delay_of(i + 1) + (last_clip && last_clip[0] ? clip_seconds(last_clip) : 0);
}

/* Step idx is being played (dialled or answered): what to play, and what follows. Lock held. */
static void deliver(int idx, hunt_play_t *out)
{
    rec_t *st = &s_clue[idx];
    hunt_clip_name(st->c.id, out->clip, sizeof(out->clip));
    s_last_heard = idx;
    if (st->c.answer[0]) {
        out->question = idx;
        out->answer_len = (int)strlen(st->c.answer);
    } else {
        out->repeat = s_cfg.repeat_offer && !chained(idx);
        finished(idx, out->clip, out);
    }
}

void hunt_dialed(int idx, hunt_play_t *out)
{
    memset(out, 0, sizeof(*out));
    out->question = -1;
    out->next = -1;
    lock();
    check_timeout();
    if (!s_cfg.enabled) { unlock(); out->too_early = true; return; }
    if (idx == -1) {   /* the replay number: the last step heard here */
        int last = s_last_heard;
        if (last >= 0 && last < s_n) {
            hunt_clip_name(s_clue[last].c.id, out->clip, sizeof(out->clip));
            if (s_clue[last].c.answer[0] && last > s_progress) {   /* still unanswered: ask it */
                out->question = last;
                out->answer_len = (int)strlen(s_clue[last].c.answer);
            } else {
                out->repeat = s_cfg.repeat_offer && !s_clue[last].c.answer[0] && !chained(last);
            }
        }
        unlock();
        if (last >= 0) activity_log("Scavenger hunt: step %d again", last + 1);
        else out->too_early = true;
        return;
    }
    if (idx < 0 || idx >= s_n) { unlock(); out->too_early = true; return; }
    if (s_cfg.in_order && idx > s_progress + 1) {
        unlock();
        out->too_early = true;
        activity_log("Scavenger hunt: step %d's number dialled too early (done so far: %d)", idx + 1, s_progress + 1);
        return;
    }
    /* A run of same-call steps left unfinished (hung up): its number picks up where it stopped. */
    if (idx <= s_progress && s_progress + 1 < s_n && s_clue[s_progress + 1].c.follow &&
        chain_head(s_progress + 1) == idx) idx = s_progress + 1;
    deliver(idx, out);
    unlock();
    activity_log("Scavenger hunt: step %d of %d", idx + 1, s_n);
}

void hunt_ring_answered(int step, hunt_play_t *out)
{
    memset(out, 0, sizeof(*out));
    out->question = -1;
    out->next = -1;
    lock();
    if (step < 0 || step >= s_n) { unlock(); return; }
    deliver(step, out);
    out->clip[0] = '\0';   /* telephony is already playing it */
    unlock();
}

void hunt_answer(int step, const char *digits, hunt_play_t *out)
{
    memset(out, 0, sizeof(*out));
    out->question = -1;
    out->next = -1;
    lock();
    if (step < 0 || step >= s_n || !s_clue[step].c.answer[0]) { unlock(); return; }
    if (strcmp(digits, s_clue[step].c.answer) != 0) {
        out->wrong = true;
        if (s_cfg.enabled && s_wrong[0] && clip_exists(WRONG_CLIP)) snprintf(out->clip, sizeof(out->clip), "%s", WRONG_CLIP);
        unlock();
        activity_log("Scavenger hunt: step %d: wrong answer %s", step + 1, digits);
        return;
    }
    char clip[32];
    hunt_right_clip_name(s_clue[step].c.id, clip, sizeof(clip));
    if (s_clue[step].right && clip_exists(clip)) snprintf(out->clip, sizeof(out->clip), "%s", clip);
    finished(step, out->clip, out);
    unlock();
    activity_log("Scavenger hunt: step %d answered", step + 1);
}

void hunt_question_abandoned(int step)
{
    hunt_play_t p;
    memset(&p, 0, sizeof(p));
    lock();
    int head = step >= 0 && step < s_n ? chain_head(step) : -1;
    bool again = head >= 0 && step > s_progress && s_clue[head].c.ring;
    if (again) {   /* it came as a call: call again, starting where it stopped */
        snprintf(p.ring, sizeof(p.ring), "%s", s_clue[step].c.phone[0] ? s_clue[step].c.phone
                                               : (s_follower ? s_owner_num : homecall_number(0)));
        p.ring_clue = step;
        p.ring_delay_s = delay_of(head);
    }
    unlock();
    if (again) {
        activity_log("Scavenger hunt: step %d hung up before the answer: it rings again", step + 1);
        hunt_play_ring(&p);
    }
}

void hunt_follow(int step, hunt_play_t *out)
{
    memset(out, 0, sizeof(*out));
    out->question = -1;
    out->next = -1;
    lock();
    if (step >= 0 && step < s_n) deliver(step, out);
    unlock();
    if (out->clip[0]) activity_log("Scavenger hunt: step %d follows on", step + 1);
}

void hunt_play_ring(const hunt_play_t *out)
{
    if (out->ring[0]) hunt_ring(out->ring, out->ring_clue, out->ring_delay_s);
}

bool hunt_wrong_clip(char *out, size_t len)
{
    lock();
    bool on = s_cfg.enabled && s_wrong[0] && clip_exists(WRONG_CLIP);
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

typedef struct {
    char ip[16]; char number[12]; char token[20];
    int delay_s; size_t size; bool repeat; int rings; uint32_t hid; int step;
} remote_t;

/* Sends the ring request to another board. */
static void ring_remote_task(void *arg)
{
    remote_t *rq = arg;
    char url[64], body[160];
    snprintf(url, sizeof(url), "http://%s/hunt_ring", rq->ip);
    int blen = snprintf(body, sizeof(body), "n=%s&d=%d&t=%s&s=%u&r=%d&c=%d&h=%lu&k=%d", rq->number, rq->delay_s,
                        rq->token, (unsigned)rq->size, rq->repeat ? 1 : 0, rq->rings, (unsigned long)rq->hid, rq->step);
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

void hunt_ring(const char *number, int clue, int delay_s)
{
    char clip[32];
    lock();
    bool ok = clue >= 0 && clue < s_n;
    bool repeat = false;
    int rings = HUNT_RINGS_DEFAULT;
    uint32_t hid = s_hid;
    if (ok) {
        hunt_clip_name(s_clue[clue].c.id, clip, sizeof(clip));
        repeat = s_cfg.repeat_offer && !s_clue[clue].c.answer[0] && !chained(clue);
        rings = rings_of(&s_clue[clue].c);
    }
    unlock();
    if (!ok) return;
    if (delay_s < 0) delay_s = 0;
    if (delay_s > HUNT_DELAY_MAX + 600) delay_s = HUNT_DELAY_MAX + 600;
    for (int line = 0; line < 2; line++) {
        if (strcmp(homecall_number(line), number) == 0) {   /* one of this board's own lines */
            if (s_ring_fn) s_ring_fn(line, clip, delay_s, repeat, rings, clue);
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
        activity_log("Scavenger hunt: can't ring %s: step %d has no audio yet", number, clue + 1);
        free(rq);
        return;
    }
    snprintf(rq->number, sizeof(rq->number), "%s", number);
    rq->delay_s = delay_s;
    rq->repeat = repeat;
    rq->rings = rings;
    rq->hid = hid;
    rq->step = clue;
    token_new(clip, rq->token, sizeof(rq->token));
    if (xTaskCreate(ring_remote_task, "hunt_ring", 4096, rq, tskIDLE_PRIORITY + 2, NULL) != pdPASS) free(rq);
}

typedef struct { char ip[16]; char token[20]; int line; int delay_s; size_t size; bool repeat; int rings; int step; } fetch_t;

/* Fetches the step from the board that asked, then rings. */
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
                    /* More than the size it announced: stop, don't fill the storage with it. */
                    if (got + (size_t)n > len || storage_write_chunk(&w, chunk, (size_t)n) != ESP_OK) { ok = false; break; }
                    got += (size_t)n;
                }
                if (ok && got == (size_t)len) storage_write_end(&w);
                else { storage_write_abort(&w); ok = false; }
            }
            free(chunk);
        }
    }
    if (c) esp_http_client_cleanup(c);
    if (ok && s_ring_fn) s_ring_fn(f->line, HUNT_RX_CLIP, f->delay_s, f->repeat, f->rings, f->step);
    else if (!ok) activity_log("Scavenger hunt: couldn't fetch the step from %s", f->ip);
    free(f);
    vTaskDelete(NULL);
}

esp_err_t hunt_accept_ring(const char *src_ip, const char *token, const char *number, int delay_s,
                           size_t size, bool repeat, int rings, uint32_t hid, int step)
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
    f->rings = rings >= 1 && rings <= HUNT_RINGS_MAX ? rings : HUNT_RINGS_DEFAULT;
    lock();
    /* Carry on from this step afterwards only with the same hunt here. */
    f->step = hid && hid == s_hid && step >= 0 && step < s_n ? step : -1;
    unlock();
    f->delay_s = delay_s < 0 ? 0 : delay_s > HUNT_DELAY_MAX + 600 ? HUNT_DELAY_MAX + 600 : delay_s;
    if (xTaskCreate(fetch_task, "hunt_fetch", 4096, f, tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        free(f);
        return ESP_ERR_NO_MEM;
    }
    activity_log("Scavenger hunt: %s asked line %d to ring", src_ip, line + 1);
    return ESP_OK;
}

/* ---- several phones: sending the hunt, and shared progress ---- */

/* POSTs a form to another board's /hunt_peer. Returns the HTTP status (-1: no answer). */
static int post_peer(const char *ip, const char *body)
{
    char url[48];
    snprintf(url, sizeof(url), "http://%s/hunt_peer", ip);
    esp_http_client_config_t cfg = { .url = url, .method = HTTP_METHOD_POST, .timeout_ms = 5000 };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    int status = -1, blen = (int)strlen(body);
    if (c) {
        esp_http_client_set_header(c, "Content-Type", "application/x-www-form-urlencoded");
        if (esp_http_client_open(c, blen) == ESP_OK && esp_http_client_write(c, body, blen) == blen) {
            esp_http_client_fetch_headers(c);
            status = esp_http_client_get_status_code(c);
        }
        esp_http_client_cleanup(c);
    }
    return status;
}

/* The other phones in the hunt: every step's phone, plus (on a phone the
 * hunt was sent to) the board it came from. Lock held. */
static int other_phones(hunt_peer_t *out, int max)
{
    const char *nums[HUNT_CLUES_MAX + 1];
    int nn = 0;
    if (s_follower && s_owner_num[0]) nums[nn++] = s_owner_num;
    for (int i = 0; i < s_n; i++)
        if (valid_number(s_clue[i].c.phone)) nums[nn++] = s_clue[i].c.phone;
    int n = 0;
    for (int k = 0; k < nn && n < max; k++) {
        if (my_number(nums[k])) continue;
        hunt_peer_t p = { 0 };
        snprintf(p.number, sizeof(p.number), "%s", nums[k]);
        if (!homecall_lookup(nums[k], p.ip, sizeof(p.ip), p.name, sizeof(p.name))) {
            if (s_follower && strcmp(nums[k], s_owner_num) == 0) {
                snprintf(p.ip, sizeof(p.ip), "%s", s_owner_ip);
                snprintf(p.name, sizeof(p.name), "%s", s_owner_name);
            }
        }
        bool dup = false;
        for (int j = 0; j < n && !dup; j++)
            dup = strcmp(out[j].number, p.number) == 0 || (p.ip[0] && strcmp(out[j].ip, p.ip) == 0);
        if (!dup) out[n++] = p;
    }
    return n;
}

typedef struct { char ip[HUNT_PEERS_MAX][16]; int n; char body[112]; } bcast_t;

static void bcast_task(void *arg)
{
    bcast_t *b = arg;
    for (int i = 0; i < b->n; i++) {
        int st = post_peer(b->ip[i], b->body);
        if (st != 200) ESP_LOGW(TAG, "progress to %s: HTTP %d", b->ip[i], st);
    }
    free(b);
    vTaskDelete(NULL);
}

/* Tells the other phones how far the hunt has got. Lock held. */
static void broadcast_progress(void)
{
    if (!s_hid) return;   /* never sent: nobody else has it */
    hunt_peer_t p[HUNT_PEERS_MAX];
    int n = other_phones(p, HUNT_PEERS_MAX);
    bcast_t *b = calloc(1, sizeof(*b));
    if (!b) return;
    for (int i = 0; i < n; i++) if (p[i].ip[0]) snprintf(b->ip[b->n++], 16, "%s", p[i].ip);
    snprintf(b->body, sizeof(b->body), "op=progress&h=%lu&e=%lu&p=%d&en=%d", (unsigned long)s_hid,
             (unsigned long)s_epoch, s_progress, s_cfg.enabled ? 1 : 0);
    if (b->n == 0 || xTaskCreate(bcast_task, "hunt_bcast", 4096, b, tskIDLE_PRIORITY + 2, NULL) != pdPASS) free(b);
}

esp_err_t hunt_peer_progress(const char *src_ip, uint32_t hid, uint32_t epoch, int prog, bool enabled)
{
    lock();
    if (!s_hid || hid != s_hid) { unlock(); return ESP_ERR_NOT_FOUND; }
    if (epoch < s_epoch) { unlock(); return ESP_OK; }   /* from before a "start over" */
    if (prog >= s_n) prog = s_n - 1;
    if (prog < -1) prog = -1;
    if (epoch > s_epoch) { s_epoch = epoch; s_progress = prog; s_last_heard = -1; }
    else if (prog > s_progress) s_progress = prog;
    if (prog >= 0) {
        s_progress_ts = clock_set() ? (int64_t)time(NULL) : 0;
        s_progress_up_s = uptime_s();
    } else {
        s_progress_ts = 0;
    }
    save_progress();
    /* On/off only from the board the hunt is set up on. */
    if (s_follower && strcmp(src_ip, s_owner_ip) == 0 && enabled != s_cfg.enabled) {
        s_cfg.enabled = enabled;
        save_cfg();
        register_codes();
        activity_log("Scavenger hunt %s (from %s)", enabled ? "on" : "off", s_owner_name);
    }
    unlock();
    return ESP_OK;
}

bool hunt_follower(char *owner_name, size_t name_len, char *owner_ip, size_t ip_len)
{
    lock();
    bool f = s_follower;
    if (owner_name) snprintf(owner_name, name_len, "%s", s_owner_name);
    if (owner_ip) snprintf(owner_ip, ip_len, "%s", s_owner_ip);
    unlock();
    return f;
}

bool hunt_unsent(void) { return s_dirty && !s_follower; }

int hunt_peers(hunt_peer_t *out, int max)
{
    lock();
    int n = other_phones(out, max);
    for (int i = 0; i < n; i++) {   /* add what each said about the last send */
        for (int j = 0; j < s_npeer; j++) {
            if (strcmp(s_peer[j].number, out[i].number) == 0) {
                out[i].state = s_peer[j].state;
                out[i].when_s = s_peer[j].when_s;
                snprintf(out[i].msg, sizeof(out[i].msg), "%s", s_peer[j].msg);
            }
        }
    }
    unlock();
    return n;
}

typedef struct { hunt_peer_t p[HUNT_PEERS_MAX]; int n; char token[20]; } send_t;

static void set_peer_state(const char *number, const char *ip, int state, const char *msg)
{
    lock();
    for (int j = 0; j < s_npeer; j++) {
        if ((number && strcmp(s_peer[j].number, number) == 0) || (ip && ip[0] && strcmp(s_peer[j].ip, ip) == 0)) {
            s_peer[j].state = state;
            s_peer[j].when_s = uptime_s();
            snprintf(s_peer[j].msg, sizeof(s_peer[j].msg), "%s", msg);
        }
    }
    unlock();
}

static void send_task(void *arg)
{
    send_t *t = arg;
    char body[64];
    snprintf(body, sizeof(body), "op=sync&t=%s", t->token);
    for (int i = 0; i < t->n; i++) {
        hunt_peer_t *p = &t->p[i];
        if (!p->ip[0]) continue;
        int st = post_peer(p->ip, body);
        set_peer_state(p->number, NULL, st == 200 ? HUNT_PEER_SENDING : HUNT_PEER_FAILED,
                       st == 200 ? "fetching the hunt" : st == 409 ? "has a hunt of its own: delete its steps first"
                       : st == 404 || st == 405 ? "its firmware is too old for shared hunts"
                       : st < 0 ? "didn't answer" : "refused");
    }
    free(t);
    vTaskDelete(NULL);
}

esp_err_t hunt_send(char *msg, size_t msg_len)
{
    send_t *t = calloc(1, sizeof(*t));
    if (!t) { snprintf(msg, msg_len, "Out of memory"); return ESP_ERR_NO_MEM; }
    lock();
    if (s_follower) {
        unlock(); free(t);
        snprintf(msg, msg_len, "This hunt is set up on %s: send it from there", s_owner_name);
        return ESP_ERR_INVALID_STATE;
    }
    t->n = other_phones(t->p, HUNT_PEERS_MAX);
    if (t->n == 0) {
        unlock(); free(t);
        snprintf(msg, msg_len, "No other phone is in this hunt yet: pick one as a step's phone");
        return ESP_ERR_NOT_FOUND;
    }
    if (!s_hid) { s_hid = esp_random() | 1; }
    s_dirty = false;
    save_cfg();
    if (!s_peer) s_peer = calloc(HUNT_PEERS_MAX, sizeof(hunt_peer_t));
    s_npeer = s_peer ? t->n : 0;
    int missing = 0;
    for (int i = 0; i < s_npeer; i++) {
        s_peer[i] = t->p[i];
        s_peer[i].when_s = uptime_s();
        s_peer[i].state = t->p[i].ip[0] ? HUNT_PEER_SENDING : HUNT_PEER_FAILED;
        snprintf(s_peer[i].msg, sizeof(s_peer[i].msg), "%s", t->p[i].ip[0] ? "sending" : "not found on the network");
        if (!t->p[i].ip[0]) missing++;
    }
    unlock();
    token_new("*", t->token, sizeof(t->token));
    if (xTaskCreate(send_task, "hunt_send", 4096, t, tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        free(t);
        snprintf(msg, msg_len, "Couldn't start");
        return ESP_ERR_NO_MEM;
    }
    snprintf(msg, msg_len, "Sending to %d phone%s%s", s_npeer - missing, s_npeer - missing == 1 ? "" : "s",
             missing ? " (some aren't on the network)" : "");
    activity_log("Scavenger hunt: sent to the other phones");
    return ESP_OK;
}

void hunt_sync_report(const char *src_ip, bool ok, const char *msg)
{
    set_peer_state(NULL, src_ip, ok ? HUNT_PEER_OK : HUNT_PEER_FAILED, msg);
}

/* This board's own number, for "this phone" in what another board receives. */
static const char *own_number(void) { return homecall_number(0)[0] ? homecall_number(0) : homecall_number(1); }

/* The hunt as text for another board (GET /hunt_export): line k, false past the end.
 *   H hid epoch progress owner_number owner_name
 *   C enabled in_order timeout_h ring_delay_s repeat_offer replay_code
 *   W wrong_clip_size wrong_text
 *   R repeat_text
 *   S id phone ring code delay rings answer clip_size right_clip_size text right   (one per step)
 * "This phone" ("") goes out as this board's number. */
bool hunt_export_line(int k, char *out, size_t len)
{
    size_t sz = 0;
    lock();
    bool ok = true;
    if (k == 0) {
        char name[32];
        board_name_get(name, sizeof(name));
        for (char *p = name; *p; p++) if (*p == '\t') *p = ' ';
        snprintf(out, len, "H\t%lu\t%lu\t%d\t%s\t%s\n", (unsigned long)s_hid, (unsigned long)s_epoch, s_progress,
                 own_number(), name);
    } else if (k == 1) {
        snprintf(out, len, "C\t%d\t%d\t%u\t%u\t%d\t%s\n", s_cfg.enabled, s_cfg.in_order, (unsigned)s_cfg.timeout_h,
                 (unsigned)s_cfg.ring_delay_s, s_cfg.repeat_offer, s_cfg.replay_code);
    } else if (k == 2) {
        if (!s_wrong[0] || storage_where(WRONG_CLIP, &sz) == STORAGE_WHERE_NONE) sz = 0;
        snprintf(out, len, "W\t%u\t%s\n", (unsigned)sz, s_wrong);
    } else if (k == 3) {
        snprintf(out, len, "R\t%s\n", s_repeat);
    } else if (k >= 4 && k - 4 < s_n) {
        rec_t *c = &s_clue[k - 4];
        char clip[24];
        size_t rsz = 0;
        hunt_clip_name(c->c.id, clip, sizeof(clip));
        if (storage_where(clip, &sz) == STORAGE_WHERE_NONE) sz = 0;
        hunt_right_clip_name(c->c.id, clip, sizeof(clip));
        if (!c->right || storage_where(clip, &rsz) == STORAGE_WHERE_NONE) rsz = 0;
        snprintf(out, len, "S\t%u\t%s\t%d\t%s\t%u\t%u\t%s\t%u\t%u\t%s\t%s\n", (unsigned)c->c.id,
                 c->c.phone[0] ? c->c.phone : own_number(), START_OF(c->c), c->c.code,
                 (unsigned)c->c.delay_s, (unsigned)rings_of(&c->c), c->c.answer, (unsigned)sz, (unsigned)rsz,
                 c->text, c->right ? c->right : "");
    } else {
        ok = false;
    }
    unlock();
    return ok;
}

bool hunt_export_clip(unsigned id, char *clip, size_t len)
{
    if (id == 0) { snprintf(clip, len, "%s", WRONG_CLIP); return true; }
    bool right = id >= HUNT_RIGHT_CLIP_ID;
    if (right) id -= HUNT_RIGHT_CLIP_ID;
    lock();
    bool ok = false;
    for (int i = 0; i < s_n && !ok; i++) ok = s_clue[i].c.id == id;
    unlock();
    if (ok && right) hunt_right_clip_name((uint16_t)id, clip, len);
    else if (ok) hunt_clip_name((uint16_t)id, clip, len);
    return ok;
}

/* ---- receiving a hunt from another board ---- */

typedef struct {
    char     ip[16], token[20];
    /* what came in */
    rec_t    clue[HUNT_CLUES_MAX];
    uint32_t csize[HUNT_CLUES_MAX], rsize[HUNT_CLUES_MAX];
    int      n;
    hunt_cfg_t cfg;
    char     wrong[WRONG_MAX], repeat[WRONG_MAX];
    uint32_t wsize, hid, epoch;
    int      progress;
    char     owner_num[12], owner_name[32];
    bool     have_h, have_c;
} pull_t;

static void pull_line(pull_t *p, char *line)
{
    char *f[12] = { line };
    int nf = 1;
    for (char *q = line; *q && nf < 12; q++) if (*q == '\t') { *q = '\0'; f[nf++] = q + 1; }
    switch (line[0]) {
    case 'H':
        if (nf < 6) return;
        p->hid = strtoul(f[1], NULL, 10); p->epoch = strtoul(f[2], NULL, 10); p->progress = atoi(f[3]);
        snprintf(p->owner_num, sizeof(p->owner_num), "%s", f[4]);
        snprintf(p->owner_name, sizeof(p->owner_name), "%s", f[5]);
        p->have_h = true;
        break;
    case 'C':
        if (nf < 7) return;
        p->cfg.enabled = atoi(f[1]); p->cfg.in_order = atoi(f[2]);
        p->cfg.timeout_h = (uint16_t)atoi(f[3]); p->cfg.ring_delay_s = (uint16_t)atoi(f[4]);
        p->cfg.repeat_offer = atoi(f[5]);
        snprintf(p->cfg.replay_code, sizeof(p->cfg.replay_code), "%s", f[6]);
        p->have_c = true;
        break;
    case 'W':
        if (nf < 3) return;
        p->wsize = strtoul(f[1], NULL, 10);
        snprintf(p->wrong, sizeof(p->wrong), "%s", f[2]);
        break;
    case 'R':
        if (nf < 2) return;
        snprintf(p->repeat, sizeof(p->repeat), "%s", f[1]);
        break;
    case 'S': {
        if (nf < 12 || p->n >= HUNT_CLUES_MAX) return;
        rec_t *c = &p->clue[p->n];
        long id = strtol(f[1], NULL, 10);
        if (id <= 0 || id > 65535) return;
        c->c.id = (uint16_t)id;
        snprintf(c->c.phone, sizeof(c->c.phone), "%s", f[2]);
        set_start(&c->c, atoi(f[3]));
        snprintf(c->c.code, sizeof(c->c.code), "%s", f[4]);
        c->c.delay_s = (uint16_t)strtoul(f[5], NULL, 10);
        c->c.rings = (uint8_t)strtoul(f[6], NULL, 10);
        snprintf(c->c.answer, sizeof(c->c.answer), "%s", f[7]);
        p->csize[p->n] = strtoul(f[8], NULL, 10);
        p->rsize[p->n] = strtoul(f[9], NULL, 10);
        c->text = strndup(f[10], HUNT_TEXT_MAX - 1);
        if (f[11][0]) c->right = strndup(f[11], HUNT_TEXT_MAX - 1);
        if (c->text) p->n++;
        else free(c->right);
        break;
    }
    default:
        break;
    }
}

/* GET http://<ip><path>: passes the body to `sink` in pieces. */
static bool http_get(const char *ip, const char *path, size_t expect,
                     bool (*sink)(void *ctx, const char *data, size_t n), void *ctx)
{
    char url[96];
    snprintf(url, sizeof(url), "http://%s%s", ip, path);
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 10000, .buffer_size = 1024 };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    bool ok = false;
    size_t got = 0;
    if (c && esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        if (esp_http_client_get_status_code(c) == 200) {
            char *chunk = malloc(1024);
            ok = chunk != NULL;
            int n;
            while (ok && (n = esp_http_client_read(c, chunk, 1024)) > 0) {
                got += (size_t)n;
                /* More than the announced size (a clip), or far more text than a hunt can be: stop. */
                ok = got <= (expect ? expect : 64 * 1024) && sink(ctx, chunk, (size_t)n);
            }
            free(chunk);
            if (expect && got != expect) ok = false;
        }
    }
    if (c) esp_http_client_cleanup(c);
    return ok;
}

typedef struct { pull_t *p; char line[2 * HUNT_TEXT_MAX + 128]; size_t ll; } text_sink_t;

static bool text_sink(void *ctx, const char *d, size_t n)
{
    text_sink_t *t = ctx;
    for (size_t i = 0; i < n; i++) {
        if (d[i] != '\n') { if (t->ll < sizeof(t->line) - 1) t->line[t->ll++] = d[i]; continue; }
        t->line[t->ll] = '\0';
        t->ll = 0;
        pull_line(t->p, t->line);
    }
    return true;
}

static bool file_sink(void *ctx, const char *d, size_t n)
{
    return storage_write_chunk((storage_writer_t *)ctx, d, n) == ESP_OK;
}

static bool fetch_clip(pull_t *p, unsigned id, const char *name, size_t size)
{
    char path[64];
    snprintf(path, sizeof(path), "/hunt_export?t=%s&id=%u", p->token, id);
    storage_writer_t w;
    if (storage_write_begin_local(name, size, &w) != ESP_OK) return false;
    if (http_get(p->ip, path, size, file_sink, &w)) return storage_write_end(&w) == ESP_OK;
    storage_write_abort(&w);
    return false;
}

/* A phone in a received hunt is this board? (Every phone comes as a number.) */
static bool pull_mine(const char *where)
{
    return strcmp(where, "*") == 0 || my_number(where);
}

static void pull_task(void *arg)
{
    pull_t *p = arg;
    char msg[96];
    int fetched = 0, kept = 0, failed = 0, mine = 0;
    char path[48];
    snprintf(path, sizeof(path), "/hunt_export?t=%s", p->token);
    text_sink_t *ts = calloc(1, sizeof(*ts));
    bool ok = ts && (ts->p = p, http_get(p->ip, path, 0, text_sink, ts)) && p->have_h && p->have_c;
    free(ts);
    if (!ok) {
        snprintf(msg, sizeof(msg), "couldn't read the hunt (does the other phone have the same firmware?)");
    } else {
        /* This board needs the steps on its phone (it plays them and asks their
         * questions), and a step that rings when the one before, here, finishes
         * (it rings another board with that audio). */
        bool need[HUNT_CLUES_MAX] = { 0 }, here[HUNT_CLUES_MAX] = { 0 };
        for (int i = 0; i < p->n; i++) {
            here[i] = pull_mine(p->clue[i].c.phone);
            need[i] = here[i] || (i > 0 && p->clue[i].c.ring && pull_mine(p->clue[i - 1].c.phone));
            if (here[i]) mine++;
        }
        for (int i = 0; i < p->n; i++) {
            for (int part = 0; part < 2 && need[i]; part++) {   /* what it says, then its "when right" */
                const char *txt = part ? p->clue[i].right : p->clue[i].text;
                size_t want = part ? p->rsize[i] : p->csize[i];
                if (!txt || !want || (part && !here[i])) continue;
                char clip[24];
                if (part) hunt_right_clip_name(p->clue[i].c.id, clip, sizeof(clip));
                else hunt_clip_name(p->clue[i].c.id, clip, sizeof(clip));
                /* Same text and same size as the copy already here: keep it. */
                bool same = false;
                size_t have = 0;
                lock();
                for (int j = 0; j < s_n && !same; j++) {
                    const char *t = part ? s_clue[j].right : s_clue[j].text;
                    same = s_clue[j].c.id == p->clue[i].c.id && t && strcmp(t, txt) == 0;
                }
                unlock();
                if (same && storage_where(clip, &have) != STORAGE_WHERE_NONE && have == want) { kept++; continue; }
                if (fetch_clip(p, p->clue[i].c.id + (part ? HUNT_RIGHT_CLIP_ID : 0), clip, want)) fetched++;
                else failed++;
            }
        }
        if (mine && p->wsize) {
            if (fetch_clip(p, 0, WRONG_CLIP, p->wsize)) fetched++;
            else failed++;
        }
        lock();
        /* Clips this board no longer needs. */
        for (int j = 0; j < s_n; j++) {
            bool still = false;
            for (int i = 0; i < p->n && !still; i++) still = need[i] && p->clue[i].c.id == s_clue[j].c.id;
            if (!still) delete_clips(s_clue[j].c.id);
            rec_free(&s_clue[j]);
        }
        s_n = 0;
        if (p->n > 0 && clues_room()) {
            memcpy(s_clue, p->clue, sizeof(rec_t) * (size_t)p->n);
            s_n = p->n;
            p->n = 0;   /* the texts belong to s_clue now */
        }
        clues_trim();
        bool new_hunt = s_hid != p->hid;
        s_follower = true;
        snprintf(s_owner_ip, sizeof(s_owner_ip), "%s", p->ip);
        snprintf(s_owner_num, sizeof(s_owner_num), "%s", p->owner_num);
        snprintf(s_owner_name, sizeof(s_owner_name), "%s", p->owner_name);
        s_hid = p->hid;
        s_cfg = p->cfg;
        snprintf(s_wrong, sizeof(s_wrong), "%s", p->wrong);
        if (!s_wrong[0] || !mine) storage_delete(WRONG_CLIP);
        snprintf(s_repeat, sizeof(s_repeat), "%s", p->repeat[0] ? p->repeat : REPEAT_DEFAULT);
        if (new_hunt || p->epoch > s_epoch) { s_epoch = p->epoch; s_progress = p->progress; s_last_heard = -1; }
        else if (p->progress > s_progress) s_progress = p->progress;
        if (s_progress >= s_n) s_progress = s_n - 1;
        if (s_progress < -1) s_progress = -1;
        s_progress_up_s = uptime_s();
        s_dirty = false;
        save_clues();
        save_cfg();
        save_progress();
        register_codes();
        unlock();
        snprintf(msg, sizeof(msg), "got it: %d step%s on that phone, %d audio file%s fetched%s", mine,
                 mine == 1 ? "" : "s", fetched, fetched == 1 ? "" : "s", failed ? ", some failed" : "");
        if (failed) ok = false;
        activity_log("Scavenger hunt received from %s (%s): %d steps, %d numbers here, %d fetched, %d kept, %d failed",
                     p->owner_name, p->ip, s_n, mine, fetched, kept, failed);
    }
    /* Tell the board that sent it. */
    char body[200];
    int bl = snprintf(body, sizeof(body), "op=synced&ok=%d&m=", ok ? 1 : 0);
    for (const char *q = msg; *q && bl < (int)sizeof(body) - 4; q++) {
        unsigned char ch = (unsigned char)*q;
        if (isalnum(ch)) body[bl++] = (char)ch;
        else if (ch == ' ') body[bl++] = '+';
        else bl += snprintf(body + bl, sizeof(body) - (size_t)bl, "%%%02X", ch);
    }
    body[bl < (int)sizeof(body) ? bl : (int)sizeof(body) - 1] = '\0';
    post_peer(p->ip, body);
    for (int i = 0; i < p->n; i++) rec_free(&p->clue[i]);
    free(p);
    vTaskDelete(NULL);
}

esp_err_t hunt_accept_sync(const char *src_ip, const char *token)
{
    lock();
    bool own = !s_follower && s_n > 0;
    unlock();
    if (own) return ESP_ERR_INVALID_STATE;
    pull_t *p = calloc(1, sizeof(*p));
    if (!p) return ESP_ERR_NO_MEM;
    snprintf(p->ip, sizeof(p->ip), "%s", src_ip);
    snprintf(p->token, sizeof(p->token), "%s", token);
    p->cfg.in_order = true;
    if (xTaskCreate(pull_task, "hunt_pull", 6144, p, tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        free(p);
        return ESP_ERR_NO_MEM;
    }
    activity_log("Scavenger hunt: %s is sending its hunt", src_ip);
    return ESP_OK;
}

void hunt_clear(void)
{
    lock();
    for (int i = 0; i < s_n; i++) {
        delete_clips(s_clue[i].c.id);
        rec_free(&s_clue[i]);
    }
    s_n = 0;
    clues_trim();
    free(s_peer);
    s_peer = NULL;
    storage_delete(FILE_NAME);
    storage_delete(WRONG_CLIP);
    s_follower = false;
    s_owner_ip[0] = s_owner_num[0] = s_owner_name[0] = '\0';
    s_hid = 0;
    s_dirty = false;
    s_npeer = 0;
    s_cfg.enabled = false;
    s_progress = -1;
    s_last_heard = -1;
    s_wrong[0] = '\0';
    save_cfg();
    save_progress();
    register_codes();
    unlock();
    activity_log("Scavenger hunt cleared");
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
    /* then each step: what it says (item 2k+1), and its "when right" (2k+2) */
    int k = (i - 1) / 2;
    bool right = (i - 1) % 2;
    hunt_clue_t c;
    if (!hunt_clue(k, &c)) return false;
    if (right) {
        if (!c.answer[0] || !hunt_clue_right(k, text, text_len) || !text[0]) return false;
        hunt_right_clip_name(c.id, name, name_len);
        return true;
    }
    if (!hunt_clue_text(k, text, text_len)) return false;
    hunt_clue_t nx;
    bool followed = hunt_clue(k + 1, &nx) && nx.follow;
    if (hunt_repeat_offered() && !c.answer[0] && !followed) {   /* a clue ends with "To hear that again, dial 2." */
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
    return speech_start("the scavenger hunt", 2 * s_n + 1, speak_item, NULL);
}

int hunt_missing_audio(void)
{
    int missing = 0;
    char name[32], text[SPEECH_TEXT_MAX];
    for (int i = 0; i <= 2 * s_n; i++)
        if (speak_item(i, name, sizeof(name), text, sizeof(text), NULL) && !speech_is_current(name, text)) missing++;
    return missing;
}

/* The wrong-number message and every step as speech items, for a script on a computer. */
int hunt_speech_count(void) { return 2 * s_n + 1; }

bool hunt_speech_item(int i, char *name, size_t name_len, char *text, size_t text_len)
{
    return speak_item(i, name, name_len, text, text_len, NULL);
}
