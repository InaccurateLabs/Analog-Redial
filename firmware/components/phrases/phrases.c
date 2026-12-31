#include "phrases.h"
#include "dialplan.h"
#include "storage.h"
#include "speech.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "phrases";

#define NVS_NS "phrases"

typedef struct {
    phrases_info_t info;
    uint16_t      *ids;                             /* info.count of them, sized to fit (not PHRASES_MAX:
                                                     * that kept ~800 bytes on every board) */
    uint8_t        played[(PHRASES_MAX + 7) / 8];   /* random: played since the last reshuffle */
    int            last;                            /* random: the last index played (-1 none) */
} list_t;

static list_t            s_list[PHRASES_LISTS];
static uint16_t          s_next_id = 1;
static SemaphoreHandle_t s_mu;

static void lock(void)   { xSemaphoreTake(s_mu, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mu); }

static void file_name(int list, char *out, size_t len) { snprintf(out, len, ".phr%d.txt", list + 1); }

void phrases_clip_name(uint16_t id, char *out, size_t len) { snprintf(out, len, "ph_%u.wav", (unsigned)id); }

static uint32_t hash(const char *t)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)t; *p; p++) { h ^= *p; h *= 16777619u; }
    return h;
}

/* ---- the text file: "id\ttext\n" per phrase ---- */

/* Reads the file line by line: fn(id, text). Lines longer than the buffer are cut. */
typedef bool (*line_fn)(uint16_t id, const char *text, void *ctx);
static void read_lines(int list, line_fn fn, void *ctx)
{
    char name[16];
    file_name(list, name, sizeof(name));
    storage_reader_t r;
    if (storage_read_open(name, &r) != ESP_OK) return;
    char chunk[256], line[PHRASE_TEXT_MAX + 8];
    size_t ll = 0, n;
    bool go = true;
    while (go && (n = storage_read_chunk(&r, chunk, sizeof(chunk))) > 0) {
        for (size_t i = 0; i < n && go; i++) {
            char c = chunk[i];
            if (c == '\n') {
                line[ll] = '\0';
                char *tab = strchr(line, '\t');
                if (tab) {
                    *tab = '\0';
                    long id = strtol(line, NULL, 10);
                    if (id > 0 && id < 65536 && tab[1]) go = fn((uint16_t)id, tab + 1, ctx);
                }
                ll = 0;
            } else if (ll < sizeof(line) - 1) {
                line[ll++] = c;
            }
        }
    }
    storage_read_close(&r);
}

/* ---- NVS ---- */

static void key(char *out, size_t len, char what, int list) { snprintf(out, len, "%c%d", what, list); }

static void save_pos(int list)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    char k[8];
    key(k, sizeof(k), 'p', list);
    nvs_set_u16(h, k, (uint16_t)s_list[list].info.pos);
    nvs_commit(h);
    nvs_close(h);
}

static esp_err_t save_settings(int list)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    char k[8];
    const phrases_info_t *i = &s_list[list].info;
    key(k, sizeof(k), 'n', list); err = nvs_set_str(h, k, i->name);
    key(k, sizeof(k), 'c', list); if (err == ESP_OK) err = nvs_set_str(h, k, i->code);
    key(k, sizeof(k), 'm', list); if (err == ESP_OK) err = nvs_set_u8(h, k, i->random ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u16(h, "nextid", s_next_id);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static void register_codes(void)
{
    dialplan_extra_t x[PHRASES_LISTS];
    size_t n = 0;
    for (int i = 0; i < PHRASES_LISTS; i++) {
        if (!s_list[i].info.code[0]) continue;
        memset(&x[n], 0, sizeof(x[n]));
        snprintf(x[n].code, sizeof(x[n].code), "%s", s_list[i].info.code);
        x[n].kind = ACT_PHRASE;
        x[n].arg = i;
        n++;
    }
    dialplan_set_extras(DIALPLAN_OWNER_PHRASES, x, n);
}

static bool load_id(uint16_t id, const char *text, void *ctx)
{
    list_t *l = ctx;
    (void)text;
    if (l->info.count >= PHRASES_MAX) return false;
    if (l->info.count % 16 == 0) {   /* grow 16 at a time while reading the file */
        uint16_t *g = realloc(l->ids, (size_t)(l->info.count + 16) * sizeof(uint16_t));
        if (!g) return false;
        l->ids = g;
    }
    l->ids[l->info.count++] = id;
    if (id >= s_next_id) s_next_id = id + 1;
    return true;
}

static const char *const DEFAULT_NAMES[PHRASES_LISTS] = { "List 1", "List 2" };

/* The built-in lists, in English. Their translations are in the page's language file (assets/i18n), so the
 * firmware carries only these: the Games page shows them translated and saving stores them that way. */
static const char *const SAMPLES[PHRASES_LISTS] = {
    "It is certain.\nIt is decidedly so.\nWithout a doubt.\nYes, definitely.\nYou may rely on it.\n"
    "As I see it, yes.\nMost likely.\nOutlook good.\nYes.\nSigns point to yes.\n"
    "Reply hazy, try again.\nAsk again later.\nBetter not tell you now.\nCannot predict now.\n"
    "Concentrate and ask again.\nDon't count on it.\nMy reply is no.\nMy sources say no.\n"
    "Outlook not so good.\nVery doubtful.\n",
    "A pleasant surprise is waiting for you.\nYou will soon find something you thought was lost.\n"
    "Good news is on its way from an unexpected place.\n",
};

const char *phrases_builtin(int list) { return list >= 0 && list < PHRASES_LISTS ? SAMPLES[list] : ""; }

/* First start: list 1 gets the magic 8-ball answers (random), list 2 three sample fortunes. A list
 * that already has phrases (a board updated from earlier firmware) is left alone. */
static void seed_samples(void)
{
    char msg[80];
    for (int i = 0; i < PHRASES_LISTS; i++) {
        if (s_list[i].info.count > 0) continue;
        phrases_set_text(i, SAMPLES[i], msg, sizeof(msg));
        if (i == 0) phrases_set_list(0, NULL, s_list[0].info.code, true, msg, sizeof(msg));
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "seeded", 1);
        nvs_commit(h);
        nvs_close(h);
    }
}

void phrases_init(void)
{
    s_mu = xSemaphoreCreateMutex();
    nvs_handle_t h;
    bool open = nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK;
    if (open) nvs_get_u16(h, "nextid", &s_next_id);
    if (s_next_id == 0) s_next_id = 1;
    for (int i = 0; i < PHRASES_LISTS; i++) {
        list_t *l = &s_list[i];
        memset(l, 0, sizeof(*l));
        l->last = -1;
        snprintf(l->info.name, sizeof(l->info.name), "%s", DEFAULT_NAMES[i]);
        if (open) {
            char k[8];
            size_t len = sizeof(l->info.code);
            key(k, sizeof(k), 'c', i); nvs_get_str(h, k, l->info.code, &len);
            uint8_t m = 0;
            key(k, sizeof(k), 'm', i); nvs_get_u8(h, k, &m);
            l->info.random = m != 0;
            uint16_t p = 0;
            key(k, sizeof(k), 'p', i); nvs_get_u16(h, k, &p);
            l->info.pos = p;
        }
        read_lines(i, load_id, l);
        if (l->info.count && l->info.count % 16) {   /* give back the unused end */
            uint16_t *g = realloc(l->ids, (size_t)l->info.count * sizeof(uint16_t));
            if (g) l->ids = g;
        }
        if (l->info.pos >= l->info.count) l->info.pos = 0;
    }
    uint8_t seeded = 0;
    if (open) { nvs_get_u8(h, "seeded", &seeded); nvs_close(h); }
    register_codes();
    if (!seeded) seed_samples();
    ESP_LOGI(TAG, "%d/%d phrases", s_list[0].info.count, s_list[1].info.count);
}

void phrases_info(int list, phrases_info_t *out)
{
    memset(out, 0, sizeof(*out));
    if (list < 0 || list >= PHRASES_LISTS) return;
    lock();
    *out = s_list[list].info;
    unlock();
}

esp_err_t phrases_set_list(int list, const char *name, const char *code, bool random,
                           char *msg, size_t msg_len)
{
    if (list < 0 || list >= PHRASES_LISTS) return ESP_ERR_INVALID_ARG;
    char c[12];
    snprintf(c, sizeof(c), "%s", code ? code : "");
    dialplan_code_normalize(c);
    if (c[0]) {
        const char *why = dialplan_code_problem(c, DIALPLAN_OWNER_PHRASES);
        for (int i = 0; !why && i < PHRASES_LISTS; i++) {
            if (i == list || !s_list[i].info.code[0]) continue;
            if (strcmp(c, s_list[i].info.code) == 0) why = "Another list already uses that code";
        }
        if (why) { snprintf(msg, msg_len, "%s: %s", c, why); return ESP_ERR_INVALID_STATE; }
    }
    lock();
    list_t *l = &s_list[list];
    (void)name;   /* the lists are called List 1 and List 2 */
    snprintf(l->info.name, sizeof(l->info.name), "%s", DEFAULT_NAMES[list]);
    snprintf(l->info.code, sizeof(l->info.code), "%s", c);
    if (l->info.random != random) {
        l->info.random = random;
        memset(l->played, 0, sizeof(l->played));
        l->last = -1;
    }
    esp_err_t err = save_settings(list);
    register_codes();
    unlock();
    snprintf(msg, msg_len, err == ESP_OK ? "Saved" : "Couldn't save the settings");
    return err;
}

/* ---- replacing the text ---- */

typedef struct { uint16_t id; uint32_t h; bool kept; } old_t;
typedef struct { old_t *arr; size_t count; size_t cap; } collect_old_ctx_t;

static bool collect_old(uint16_t id, const char *text, void *ctx)
{
    collect_old_ctx_t *c = ctx;
    if (c->count >= c->cap) return false;
    old_t *o = &c->arr[c->count++];
    o->id = id;
    o->h = hash(text);
    o->kept = false;
    return true;
}

/* Next phrase line of `src` (trimmed, cut to fit, tabs as spaces) into out:
 * returns the position after it, or NULL at the end. */
static const char *next_line(const char *src, char *out, size_t len)
{
    while (*src) {
        const char *e = src;
        while (*e && *e != '\n' && *e != '\r') e++;
        const char *s = src;
        src = *e ? e + 1 : e;
        while (s < e && (*s == ' ' || *s == '\t')) s++;
        const char *t = e;
        while (t > s && (t[-1] == ' ' || t[-1] == '\t')) t--;
        size_t n = (size_t)(t - s);
        if (n == 0) continue;
        if (n > len - 1) n = len - 1;
        for (size_t i = 0; i < n; i++) out[i] = (s[i] == '\t') ? ' ' : s[i];
        out[n] = '\0';
        return src;
    }
    return NULL;
}

esp_err_t phrases_set_text(int list, const char *lines, char *msg, size_t msg_len)
{
    if (list < 0 || list >= PHRASES_LISTS) return ESP_ERR_INVALID_ARG;
    old_t *old = calloc(PHRASES_MAX, sizeof(old_t));
    uint16_t *ids = calloc(PHRASES_MAX, sizeof(uint16_t));
    if (!old || !ids) {
        free(old); free(ids);
        snprintf(msg, msg_len, "Out of memory");
        return ESP_ERR_NO_MEM;
    }
    lock();
    collect_old_ctx_t cctx = { .arr = old, .count = 0, .cap = PHRASES_MAX };
    read_lines(list, collect_old, &cctx);
    size_t n_old = cctx.count;

    /* First pass: ids (an unchanged text keeps its id) and the file's size. */
    char t[PHRASE_TEXT_MAX];
    size_t total = 0;
    int n = 0, cut = 0;
    const char *p = lines;
    while ((p = next_line(p, t, sizeof(t))) != NULL) {
        if (n >= PHRASES_MAX) { cut++; continue; }
        uint32_t h = hash(t);
        uint16_t id = 0;
        for (size_t i = 0; i < n_old && !id; i++)
            if (!old[i].kept && old[i].h == h) { old[i].kept = true; id = old[i].id; }
        if (!id) {
            id = s_next_id++;
            if (s_next_id == 0) s_next_id = 1;
        }
        ids[n++] = id;
        char num[8];
        total += (size_t)snprintf(num, sizeof(num), "%u", (unsigned)id) + 1 + strlen(t) + 1;
    }

    /* Second pass: write the file. */
    char fname[16];
    file_name(list, fname, sizeof(fname));
    esp_err_t err = ESP_OK;
    if (n == 0) {
        storage_delete(fname);
    } else {
        storage_writer_t w;
        err = storage_write_begin_local(fname, total, &w);
        if (err == ESP_OK) {
            p = lines;
            int i = 0;
            char row[PHRASE_TEXT_MAX + 8];
            while (err == ESP_OK && i < n && (p = next_line(p, t, sizeof(t))) != NULL) {
                int rl = snprintf(row, sizeof(row), "%u\t%s\n", (unsigned)ids[i++], t);
                err = storage_write_chunk(&w, row, (size_t)rl);
            }
            if (err == ESP_OK) err = storage_write_end(&w);
            else storage_write_abort(&w);
        }
    }

    int removed = 0;
    if (err == ESP_OK) {
        for (size_t i = 0; i < n_old; i++) {
            if (old[i].kept) continue;
            char clip[24];
            phrases_clip_name(old[i].id, clip, sizeof(clip));
            if (storage_delete(clip) == ESP_OK) removed++;
        }
        list_t *l = &s_list[list];
        uint16_t *g = n ? realloc(l->ids, (size_t)n * sizeof(uint16_t)) : NULL;
        if (!g) {   /* empty, or no memory: then the list reads as empty until the next start */
            free(l->ids);
            n = 0;
        }
        l->ids = g;
        if (n) memcpy(l->ids, ids, (size_t)n * sizeof(uint16_t));
        l->info.count = n;
        if (l->info.pos >= n) l->info.pos = 0;
        memset(l->played, 0, sizeof(l->played));
        l->last = -1;
        save_settings(list);   /* the id counter */
        save_pos(list);
    }
    unlock();
    free(old);
    free(ids);
    if (err != ESP_OK) snprintf(msg, msg_len, "Couldn't save the phrases (storage full?)");
    else if (cut) snprintf(msg, msg_len, "Saved the first %d phrases: a list holds %d", PHRASES_MAX, PHRASES_MAX);
    else snprintf(msg, msg_len, "Saved %d phrase%s", n, n == 1 ? "" : "s");
    (void)removed;
    return err;
}

/* ---- reading ---- */

typedef struct { phrases_each_fn fn; void *ctx; int i; } each_ctx_t;

static bool each_cb(uint16_t id, const char *text, void *ctx)
{
    each_ctx_t *e = ctx;
    return e->fn(e->i++, id, text, e->ctx);
}

void phrases_each(int list, phrases_each_fn fn, void *ctx)
{
    if (list < 0 || list >= PHRASES_LISTS) return;
    each_ctx_t e = { fn, ctx, 0 };
    lock();
    read_lines(list, each_cb, &e);
    unlock();
}

bool phrases_next(int list, char *clip, size_t clip_len)
{
    if (list < 0 || list >= PHRASES_LISTS) return false;
    lock();
    list_t *l = &s_list[list];
    int n = l->info.count, pick = -1;
    if (n > 0 && !l->info.random) {
        pick = l->info.pos < n ? l->info.pos : 0;
        l->info.pos = (pick + 1) % n;
        save_pos(list);
    } else if (n > 0) {
        int left = 0;
        for (int i = 0; i < n; i++) if (!(l->played[i / 8] & (1 << (i % 8)))) left++;
        if (left == 0) {   /* all played: a fresh round, not starting with the last one */
            memset(l->played, 0, sizeof(l->played));
            left = n;
            if (n > 1 && l->last >= 0) { l->played[l->last / 8] |= 1 << (l->last % 8); left--; }
        }
        int k = (int)(esp_random() % (uint32_t)left);
        for (int i = 0; i < n; i++) {
            if (l->played[i / 8] & (1 << (i % 8))) continue;
            if (k-- == 0) { pick = i; break; }
        }
        if (pick >= 0) {
            l->played[pick / 8] |= 1 << (pick % 8);
            l->last = pick;
        }
    }
    if (pick >= 0) phrases_clip_name(l->ids[pick], clip, clip_len);
    unlock();
    return pick >= 0;
}

void phrases_restart(int list)
{
    if (list < 0 || list >= PHRASES_LISTS) return;
    lock();
    s_list[list].info.pos = 0;
    memset(s_list[list].played, 0, sizeof(s_list[list].played));
    s_list[list].last = -1;
    save_pos(list);
    unlock();
}

/* ---- making audio ---- */

/* The batch asks for items in order 0..total-1, across the lists asked for. */
typedef struct { int first, last; } speak_ctx_t;
static speak_ctx_t s_speak;

typedef struct { int want; uint16_t id; char *text; size_t len; bool found; } find_ctx_t;

static bool find_cb(int index, uint16_t id, const char *text, void *ctx)
{
    find_ctx_t *f = ctx;
    if (index != f->want) return true;
    f->id = id;
    snprintf(f->text, f->len, "%s", text);
    f->found = true;
    return false;
}

static bool speak_item(int i, char *name, size_t name_len, char *text, size_t text_len, void *ctx)
{
    speak_ctx_t *s = ctx;
    for (int l = s->first; l <= s->last; l++) {
        int n = s_list[l].info.count;
        if (i < n) {
            find_ctx_t f = { .want = i, .text = text, .len = text_len };
            phrases_each(l, find_cb, &f);
            if (!f.found) return false;
            phrases_clip_name(f.id, name, name_len);
            return true;
        }
        i -= n;
    }
    return false;
}

esp_err_t phrases_speak(int list)
{
    if (list >= PHRASES_LISTS) return ESP_ERR_INVALID_ARG;
    s_speak.first = list < 0 ? 0 : list;
    s_speak.last = list < 0 ? PHRASES_LISTS - 1 : list;
    int total = 0;
    for (int l = s_speak.first; l <= s_speak.last; l++) total += s_list[l].info.count;
    if (total == 0) return ESP_ERR_NOT_FOUND;
    return speech_start(list < 0 ? "phrase lists" : s_list[list].info.name, total, speak_item, &s_speak);
}

typedef struct { int missing; } miss_ctx_t;

static bool miss_cb(int index, uint16_t id, const char *text, void *ctx)
{
    (void)index;
    char clip[24];
    phrases_clip_name(id, clip, sizeof(clip));
    if (!speech_is_current(clip, text)) ((miss_ctx_t *)ctx)->missing++;
    return true;
}

/* Compares the stored lines with the built-in ones as they're read. */
static bool builtin_cb(int index, uint16_t id, const char *text, void *ctx)
{
    (void)index; (void)id;
    const char **p = ctx;
    size_t n = strlen(text);
    if (strncmp(*p, text, n) != 0 || (*p)[n] != '\n') { *p = NULL; return false; }
    *p += n + 1;
    return true;
}

bool phrases_is_builtin(int list)
{
    const char *p = phrases_builtin(list);
    if (!p[0]) return false;
    phrases_each(list, builtin_cb, &p);
    return p && !p[0];
}

int phrases_missing_audio(int list)
{
    miss_ctx_t m = { 0 };
    phrases_each(list, miss_cb, &m);
    return m.missing;
}

/* Every phrase of every list, for a host-side script that makes the audio (/api/prompt_requests). */
int phrases_speech_count(void)
{
    int total = 0;
    for (int l = 0; l < PHRASES_LISTS; l++) total += s_list[l].info.count;
    return total;
}

bool phrases_speech_item(int i, char *name, size_t name_len, char *text, size_t text_len)
{
    speak_ctx_t all = { 0, PHRASES_LISTS - 1 };
    return speak_item(i, name, name_len, text, text_len, &all);
}
