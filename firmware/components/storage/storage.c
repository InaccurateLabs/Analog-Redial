#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "storage.h"
#include "sdcard.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include <sys/stat.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <errno.h>

static const char *TAG = "storage";
#define MOUNT_POINT "/assets"          /* writable: recordings + uploads */
#define SD_MOUNT_POINT "/sd"           /* mirrors sdcard.c's SD_MOUNT -- kept as a separate
                                        * literal rather than a shared header so this component
                                        * doesn't need to reach into sdcard's internals, just its
                                        * public sdcard_mounted()/sdcard_capacity() */
#define BUNDLED_MOUNT_POINT "/bundled" /* read-only-in-spirit: baked in at build time */

static bool s_bundled_mounted;

/* A bare file name: no path separators, no "..", no control characters.
 * Names arrive from URLs and upload forms, so every path below goes
 * through this; a bad name yields an empty path, which every open/stat/
 * unlink then simply fails. */
static bool safe_name(const char *name)
{
    if (!name || !name[0] || strlen(name) >= STORAGE_MAX_NAME) return false;
    if (strstr(name, "..")) return false;
    for (const char *p = name; *p; p++) {
        if (*p == '/' || *p == '\\' || (unsigned char)*p < 0x20) return false;
    }
    return true;
}

static void mount_path(char *out, size_t out_len, const char *mount, const char *name)
{
    if (safe_name(name)) snprintf(out, out_len, "%s/%s", mount, name);
    else if (out_len) out[0] = '\0';
}

static void full_path(char *out, size_t out_len, const char *name)
{
    mount_path(out, out_len, MOUNT_POINT, name);
}

static void sd_full_path(char *out, size_t out_len, const char *name)
{
    mount_path(out, out_len, SD_MOUNT_POINT, name);
}

static void bundled_path(char *out, size_t out_len, const char *name)
{
    mount_path(out, out_len, BUNDLED_MOUNT_POINT, name);
}

/* Saturate a 64-bit byte count into this chip's 32-bit size_t rather than
 * silently wrapping -- only matters for the legacy primary-backend API
 * (storage_cap_bytes() et al) once an SD card past ~4 GB is primary; the
 * dedicated *_sd() getters report the real uint64_t value instead. */
static size_t saturate_size(uint64_t v)
{
    return (v > (uint64_t)SIZE_MAX) ? SIZE_MAX : (size_t)v;
}

/* Tries the primary backend (SD if mounted, else internal), then the other
 * one, writing whichever path actually has `name` into `out`. Used by reads/
 * delete/patch so a file made before a card was inserted (or after one was
 * removed) doesn't just vanish -- see storage.h. Returns false if neither
 * backend has it (caller decides whether to also try bundled). */
static bool path_exists(const char *path)
{
    /* stat(), not access() -- list_dir() (which every existing-file listing
     * in this component goes through) already relies on stat() succeeding
     * for a file to be listed at all, so if a listed file's existence check
     * here disagrees, access() is the one that's wrong, not the file.
     * Confirmed live: several uploaded clips listed fine (stat-based) but
     * resolve_existing_path()'s old access()-based check couldn't find them
     * -- delete and even plain playback (/media/<name>) both silently 500'd
     * for files that clearly existed. */
    struct stat st;
    return stat(path, &st) == 0;
}

static bool on_sd(const char *path)
{
    return strncmp(path, SD_MOUNT_POINT "/", sizeof(SD_MOUNT_POINT)) == 0;
}

/* `sd` = the caller holds the card (sdcard_acquire()); without that hold the
 * SD backend is treated as absent. */
static bool resolve_existing_path(const char *name, char *out, size_t out_len, bool sd)
{
    if (sd) {
        sd_full_path(out, out_len, name);
        if (path_exists(out)) return true;
        full_path(out, out_len, name);
        if (path_exists(out)) return true;
    } else {
        full_path(out, out_len, name);
        if (path_exists(out)) return true;
    }
    return false;
}

static size_t s_cap;   /* internal flash usable for files: set at mount */

esp_err_t storage_init(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = MOUNT_POINT,
        .partition_label = "storage",
        .max_files = 20,
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mount failed: %s", esp_err_to_name(err));
        return err;
    }
    size_t total = 0, used = 0;
    esp_spiffs_info("storage", &total, &used);
    /* The whole partition, less the slack SPIFFS needs to garbage-collect.
     * Clips and prompts can't be evicted (is_protected_asset), so there is
     * nothing to hold space back for: a full partition just refuses the next
     * write once no recording is left to evict. */
    s_cap = total - total / 20;
    ESP_LOGI(TAG, "mounted %s: %u/%u bytes used (cap %u)",
             MOUNT_POINT, (unsigned)used, (unsigned)total, (unsigned)s_cap);

    /* Baked-in defaults (firmware/assets/ at build time -- see
     * spiffs_create_partition_image in main/CMakeLists.txt). Never
     * format-on-fail: this partition is meant to be built by the project,
     * not written to at runtime, so a mount failure just means "no bundled
     * assets this build" rather than something to paper over by erasing it. */
    esp_vfs_spiffs_conf_t bconf = {
        .base_path = BUNDLED_MOUNT_POINT,
        .partition_label = "bundled",
        .max_files = 6,
        .format_if_mount_failed = false,
    };
    err = esp_vfs_spiffs_register(&bconf);
    if (err == ESP_OK) {
        s_bundled_mounted = true;
        size_t btotal = 0, bused = 0;
        esp_spiffs_info("bundled", &btotal, &bused);
        ESP_LOGI(TAG, "mounted %s: %u/%u bytes (baked in at build time)",
                 BUNDLED_MOUNT_POINT, (unsigned)bused, (unsigned)btotal);
    } else {
        ESP_LOGW(TAG, "bundled assets partition not mounted: %s (nothing baked in this build?)",
                 esp_err_to_name(err));
    }
    return ESP_OK;
}

static size_t dir_used_bytes(const char *mount)
{
    size_t total = 0;
    DIR *d = opendir(mount);
    if (!d) return 0;
    struct dirent *de;
    char path[288];
    struct stat st;
    while ((de = readdir(d)) != NULL) {
        snprintf(path, sizeof(path), "%s/%s", mount, de->d_name);
        if (stat(path, &st) == 0) total += (size_t)st.st_size;
    }
    closedir(d);
    return total;
}

size_t storage_used_bytes_internal(void) { return dir_used_bytes(MOUNT_POINT); }
size_t storage_cap_bytes_internal(void) { return s_cap; }

static esp_err_t backup_file_ok(const char *name) { return name[0] && !strchr(name, '/') && strcmp(name, "..") != 0 ? ESP_OK : ESP_FAIL; }

esp_err_t storage_backup_stream(storage_sink_fn sink, void *ctx)
{
    if (!sink("ARBACKUP1\n", 10, ctx)) return ESP_FAIL;
    uint8_t *buf = malloc(2048);
    DIR *d = opendir(MOUNT_POINT);
    if (!buf || !d) { free(buf); if (d) closedir(d); return ESP_ERR_NO_MEM; }
    struct dirent *ent;
    esp_err_t err = ESP_OK;
    while (err == ESP_OK && (ent = readdir(d)) != NULL) {
        if (strlen(ent->d_name) >= STORAGE_MAX_NAME || backup_file_ok(ent->d_name) != ESP_OK) continue;
        char path[300];
        full_path(path, sizeof(path), ent->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) continue;
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        char hdr[64];
        int hl = snprintf(hdr, sizeof(hdr), "F\t%s\t%u\n", ent->d_name, (unsigned)st.st_size);
        bool ok = sink(hdr, (size_t)hl, ctx);
        size_t left = (size_t)st.st_size;
        while (ok && left > 0) {
            size_t n = fread(buf, 1, left < 2048 ? left : 2048, f);
            if (n == 0) { memset(buf, 0, 2048); n = left < 2048 ? left : 2048; }   /* a file that shrank: pad, so the stream stays valid */
            ok = sink(buf, n, ctx);
            left -= n;
        }
        fclose(f);
        if (ok) ok = sink("\n", 1, ctx);
        if (!ok) err = ESP_FAIL;
    }
    closedir(d);
    free(buf);
    if (err == ESP_OK && !sink("END\n", 4, ctx)) err = ESP_FAIL;
    return err;
}

enum { RS_MAGIC = 0, RS_HDR, RS_DATA, RS_NL, RS_DONE, RS_BAD };

void storage_restore_init(storage_restore_t *r) { memset(r, 0, sizeof(*r)); r->state = RS_MAGIC; }

static void restore_close(storage_restore_t *r, bool ok)
{
    if (!r->open) return;
    if (ok) { if (storage_write_end(&r->w) != ESP_OK) r->failed++; else r->files++; }
    else { storage_write_abort(&r->w); r->failed++; }
    r->open = false;
}

esp_err_t storage_restore_feed(storage_restore_t *r, const uint8_t *p, size_t n)
{
    while (n > 0 && r->state != RS_BAD && r->state != RS_DONE) {
        if (r->state == RS_DATA) {
            size_t k = n < r->remain ? n : r->remain;
            if (r->open && storage_write_chunk(&r->w, p, k) != ESP_OK) { restore_close(r, false); }
            r->remain -= k; r->bytes += k; p += k; n -= k;
            if (r->remain == 0) { restore_close(r, r->open); r->state = RS_NL; }
            continue;
        }
        char c = (char)*p++;
        n--;
        if (r->state == RS_NL) { if (c != '\n') r->state = RS_BAD; else r->state = RS_HDR; r->hlen = 0; continue; }
        if (r->hlen < (int)sizeof(r->hdr) - 1) r->hdr[r->hlen++] = c; else { r->state = RS_BAD; continue; }
        if (c != '\n') continue;
        r->hdr[r->hlen - 1] = '\0';
        r->hlen = 0;
        if (r->state == RS_MAGIC) { r->state = strcmp(r->hdr, "ARBACKUP1") == 0 ? RS_HDR : RS_BAD; continue; }
        if (strcmp(r->hdr, "END") == 0) { r->state = RS_DONE; continue; }
        char *t1 = strchr(r->hdr, '\t');
        char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (r->hdr[0] != 'F' || !t1 || !t2) { r->state = RS_BAD; continue; }
        *t2 = '\0';
        const char *name = t1 + 1;
        size_t size = (size_t)strtoul(t2 + 1, NULL, 10);
        if (strlen(name) >= STORAGE_MAX_NAME || backup_file_ok(name) != ESP_OK || size == 0) { r->state = RS_BAD; continue; }
        snprintf(r->name, sizeof(r->name), "%s", name);
        r->remain = size;
        r->open = storage_write_begin_local(r->name, size, &r->w) == ESP_OK;
        if (!r->open) r->failed++;      /* its bytes are still read past, so the rest restores */
        r->state = RS_DATA;
    }
    return r->state == RS_BAD ? ESP_ERR_INVALID_RESPONSE : ESP_OK;
}

esp_err_t storage_restore_finish(storage_restore_t *r)
{
    restore_close(r, false);
    return (r->state == RS_DONE && r->failed == 0) ? ESP_OK : ESP_FAIL;
}

static volatile uint32_t s_generation;
static float s_write_kbs;                 /* the last big internal write, KB/s; 0 = none yet */
#define SLOW_WRITE_KBS 40.0f
float storage_write_kbs(void) { return s_write_kbs; }
bool storage_writes_slow(void) { return s_write_kbs > 0 && s_write_kbs < SLOW_WRITE_KBS; }

/* Hidden files (names starting with a dot) hold state, not clips: the scavenger hunt's clues (.hunt.txt), the
 * circles list (.circles.json), and the like. The Storage table doesn't list them, so a backup made from the table
 * misses them, and a format used to erase them (it took payphone's hunt, 2026-12-24). They're small, so they're kept
 * in memory across the format and written back. */
#define KEEP_MAX_FILES 16
#define KEEP_MAX_BYTES (16 * 1024)

esp_err_t storage_format_internal(void)
{
    struct { char name[STORAGE_MAX_NAME]; uint8_t *data; size_t len; } keep[KEEP_MAX_FILES];
    int nkeep = 0;
    DIR *d = opendir(MOUNT_POINT);
    struct dirent *ent;
    while (d && (ent = readdir(d)) != NULL && nkeep < KEEP_MAX_FILES) {
        if (ent->d_name[0] != '.' || strlen(ent->d_name) >= STORAGE_MAX_NAME) continue;
        char path[300];
        full_path(path, sizeof(path), ent->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || st.st_size <= 0 || st.st_size > KEEP_MAX_BYTES) continue;
        uint8_t *buf = malloc((size_t)st.st_size);
        FILE *f = buf ? fopen(path, "rb") : NULL;
        if (f && fread(buf, 1, (size_t)st.st_size, f) == (size_t)st.st_size) {
            snprintf(keep[nkeep].name, sizeof(keep[nkeep].name), "%.*s", (int)sizeof(keep[nkeep].name) - 1, ent->d_name);
            keep[nkeep].data = buf;
            keep[nkeep].len = (size_t)st.st_size;
            nkeep++;
            buf = NULL;
        }
        if (f) fclose(f);
        free(buf);
    }
    if (d) closedir(d);

    esp_err_t e = esp_spiffs_format("storage");
    s_generation++;
    s_write_kbs = 0;   /* measured afresh by the next big write */
    for (int i = 0; i < nkeep; i++) {
        /* Back to internal storage, where they came from: a plain storage_write() would put
         * them on the microSD card when one is in, and they'd go missing with the card. */
        storage_writer_t w;
        if (e == ESP_OK && storage_write_begin_local(keep[i].name, keep[i].len, &w) == ESP_OK) {
            if (storage_write_chunk(&w, keep[i].data, keep[i].len) == ESP_OK) storage_write_end(&w);
            else storage_write_abort(&w);
        }
        free(keep[i].data);
    }
    ESP_LOGW(TAG, "formatted internal storage; kept %d hidden state file(s)", nkeep);
    return e;
}

esp_err_t storage_gc(size_t bytes)
{
    size_t total = 0, used = 0;
    if (esp_spiffs_info("storage", &total, &used) != ESP_OK) return ESP_ERR_INVALID_STATE;
    return esp_spiffs_gc("storage", bytes ? bytes : (total > used ? total - used : 0));
}

/* Clean space to keep ready: a minute of recording (8 KB/s). */
#define TIDY_BYTES      (480 * 1024)
#define TIDY_STEP       2048            /* a block or so at a time: each holds the file system for about 0.2 s */
#define TIDY_STACK      3072            /* 1.8 KB used on a v4 (2026-12-26) */
#define TIDY_MIN_HEAP   (32 * 1024)     /* not when memory is short */
#define TIDY_NEVER      UINT32_MAX
static uint32_t s_tidied_gen = TIDY_NEVER;   /* s_generation when it was last tidy; TIDY_NEVER: not since boot */
static volatile bool s_tidying, s_tidy_stop;
static bool (*s_tidy_ok)(void);

static bool writing_now(void);

/* True when it got to the end. A step asks for a little more clean space than the one before; SPIFFS answers
 * at once while it already has that much, and otherwise cleans until it does. */
static bool tidy_run(void)
{
    size_t total = 0, used = 0;
    if (esp_spiffs_info("storage", &total, &used) != ESP_OK || total <= used) return true;
    size_t room = total - used, slack = total / 20;
    size_t want = room > slack ? room - slack : 0;    /* never its last 5 %: there's nothing left to gain by then */
    if (want > TIDY_BYTES) want = TIDY_BYTES;
    for (size_t n = TIDY_STEP; n <= want; n += TIDY_STEP) {
        if (s_tidy_stop || writing_now() || !s_tidy_ok()) return false;
        int64_t t0 = esp_timer_get_time();
        if (esp_spiffs_gc("storage", n) != ESP_OK) return true;    /* as clean as it gets */
        if (esp_timer_get_time() - t0 > 10000) vTaskDelay(pdMS_TO_TICKS(50));   /* it cleaned: let others in */
    }
    return true;
}

static void tidy_task(void *arg)
{
    (void)arg;
    uint32_t gen = s_generation;
    int64_t t0 = esp_timer_get_time();
    if (tidy_run()) {
        s_tidied_gen = gen;
        s_write_kbs = 0;    /* measured afresh by the next big write */
        int ms = (int)((esp_timer_get_time() - t0) / 1000);
        if (ms > 500) ESP_LOGI(TAG, "tidied internal storage in %d.%d s", ms / 1000, ms % 1000 / 100);
    }
    s_tidying = false;
    vTaskDelete(NULL);
}

/* A restart waits for the step in progress. */
static void tidy_shutdown(void)
{
    s_tidy_stop = true;
    for (int i = 0; s_tidying && i < 100; i++) vTaskDelay(pdMS_TO_TICKS(20));
}

void storage_tidy_poll(bool (*may_run)(void))
{
    if (s_tidying || s_tidy_stop || s_tidied_gen == s_generation || writing_now() || !may_run()) return;
    if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < TIDY_MIN_HEAP) return;
    static bool hooked;
    if (!hooked) hooked = esp_register_shutdown_handler(tidy_shutdown) == ESP_OK;
    s_tidy_ok = may_run;
    s_tidying = true;
    if (xTaskCreate(tidy_task, "tidy", TIDY_STACK, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) s_tidying = false;
}

size_t storage_free_bytes_internal(void)
{
    size_t used = storage_used_bytes_internal();
    size_t free_b = used < s_cap ? s_cap - used : 0;
    size_t total = 0, fs_used = 0;
    if (esp_spiffs_info("storage", &total, &fs_used) == ESP_OK && total > fs_used) {
        /* SPIFFS needs a few blocks of slack to garbage-collect; never plan on its last 5 %. */
        size_t fs_free = total - fs_used, slack = total / 20;
        fs_free = fs_free > slack ? fs_free - slack : 0;
        if (fs_free < free_b) free_b = fs_free;
    }
    return free_b;
}

/* FATFS's own accounting, not a directory walk -- faster and accounts for
 * filesystem overhead a plain file-size sum would miss. 0/0/false whenever
 * nothing's actually mounted (not configured for SD, or configured but no
 * card inserted right now). */
uint64_t storage_used_bytes_sd(void)
{
    if (!sdcard_acquire()) return 0;
    uint64_t total = 0, free_b = 0;
    esp_err_t err = sdcard_capacity(&total, &free_b);
    sdcard_release();
    if (err != ESP_OK) return 0;
    return (total > free_b) ? (total - free_b) : 0;
}

uint64_t storage_cap_bytes_sd(void)
{
    if (!sdcard_acquire()) return 0;
    uint64_t total = 0, free_b = 0;
    esp_err_t err = sdcard_capacity(&total, &free_b);
    sdcard_release();
    return (err == ESP_OK) ? total : 0;
}

bool storage_sd_present(void) { return sdcard_mounted(); }

size_t storage_used_bytes(void)
{
    return sdcard_mounted() ? saturate_size(storage_used_bytes_sd()) : storage_used_bytes_internal();
}

size_t storage_cap_bytes(void)
{
    return sdcard_mounted() ? saturate_size(storage_cap_bytes_sd()) : storage_cap_bytes_internal();
}

bool storage_using_sd(void) { return sdcard_mounted(); }

/* Audio assets (fun clips, the operator prompt, anything uploaded and wired
 * to a dial code) share this partition with user recordings but aren't
 * recordings themselves -- they're meant to outlive the recording cap, not
 * get silently deleted the first time someone fills it up leaving messages.
 * Only actual recordings (rec_*.wav from 211, voicemail_*.wav from the
 * answering machine) are fair game for automatic eviction; anything else
 * has to be deleted on purpose (web UI / storage_delete()). Denylist rather
 * than an allowlist of asset names, since clip filenames are no longer a
 * fixed naming convention (see dialplan's clip-entry table) -- only the
 * recording prefixes are known in advance.
 * (cb_*.wav, the temp file from the archived "record + callback" feature,
 * used to be protected here too -- see docs/features.md "Archived features".) */
static bool is_protected_asset(const char *name)
{
    return strncmp(name, "rec_", 4) != 0 && strncmp(name, "voicemail_", 10) != 0;
}

/* Files being written to internal flash now, so eviction never deletes one (a
 * recording started before the clock was set looks like the oldest file). The
 * entries point into the callers' storage_writer_t, which lives until end/abort. */
#define OPEN_WRITERS 4
static const char  *s_open_w[OPEN_WRITERS];
static portMUX_TYPE s_open_lock = portMUX_INITIALIZER_UNLOCKED;

static bool writing_now(void)
{
    bool r = false;
    portENTER_CRITICAL(&s_open_lock);
    for (int i = 0; i < OPEN_WRITERS && !r; i++) r = s_open_w[i] != NULL;
    portEXIT_CRITICAL(&s_open_lock);
    return r;
}

static void open_add(const char *path)
{
    portENTER_CRITICAL(&s_open_lock);
    for (int i = 0; i < OPEN_WRITERS; i++) if (!s_open_w[i]) { s_open_w[i] = path; break; }
    portEXIT_CRITICAL(&s_open_lock);
}

static void open_remove(const char *path)
{
    portENTER_CRITICAL(&s_open_lock);
    for (int i = 0; i < OPEN_WRITERS; i++) if (s_open_w[i] == path) s_open_w[i] = NULL;
    portEXIT_CRITICAL(&s_open_lock);
}

static bool being_written(const char *path)
{
    bool r = false;
    portENTER_CRITICAL(&s_open_lock);
    for (int i = 0; i < OPEN_WRITERS && !r; i++) r = s_open_w[i] && strcmp(s_open_w[i], path) == 0;
    portEXIT_CRITICAL(&s_open_lock);
    return r;
}

/* Deletes the single oldest *evictable* file (by mtime), skipping protected
 * assets and files being written. False if there was nothing evictable. */
static bool evict_oldest(size_t *freed)
{
    *freed = 0;
    DIR *d = opendir(MOUNT_POINT);
    if (!d) return false;
    struct dirent *de;
    char path[288], oldest_path[288] = {0};
    struct stat st, oldest_st = { .st_mtime = 0 };
    bool found = false;

    while ((de = readdir(d)) != NULL) {
        if (is_protected_asset(de->d_name)) continue;
        full_path(path, sizeof(path), de->d_name);
        if (being_written(path) || stat(path, &st) != 0) continue;
        if (!found || st.st_mtime < oldest_st.st_mtime) {
            found = true;
            oldest_st = st;
            strncpy(oldest_path, path, sizeof(oldest_path) - 1);
        }
    }
    closedir(d);
    if (!found) return false;
    size_t sz = (size_t)oldest_st.st_size;
    ESP_LOGI(TAG, "evicting %s (%u bytes) to make room", oldest_path, (unsigned)sz);
    if (unlink(oldest_path) != 0) return false;
    *freed = sz;
    return true;
}

/* `prefer_sd` false forces internal flash regardless of whether a card is
 * mounted -- see storage_write_begin_local() in storage.h for why (clips/
 * prompts need to survive the card being pulled mid-use; only real
 * recordings should follow it). */
static esp_err_t write_begin_ex(const char *name, size_t expected_len, bool prefer_sd,
                                 bool growing, storage_writer_t *w)
{
    w->file = NULL;
    w->path[0] = '\0';
    w->sd_held = false;
    w->bytes = 0;
    w->us = 0;
    w->more = false;
    w->budget = 0;
    bool sd = prefer_sd && sdcard_acquire();
    w->sd_held = sd;
    w->internal = !sd;   /* released by storage_write_end()/_abort(), or below on failure */

    if (sd) {
        /* No eviction on SD -- see storage.h. A card is big enough that
         * silently deleting old recordings to make room would be a bad
         * surprise; fail instead once it's genuinely out of free space. */
        uint64_t total = 0, free_b = 0;
        if (sdcard_capacity(&total, &free_b) == ESP_OK && (uint64_t)expected_len > free_b) {
            sdcard_release();
            w->sd_held = false;
            return ESP_ERR_NO_MEM;
        }
        sd_full_path(w->path, sizeof(w->path), name);
    } else {
        if (expected_len > s_cap) {
            return ESP_ERR_INVALID_SIZE;
        }
        full_path(w->path, sizeof(w->path), name);

        /* A forced-local write (prefer_sd=false) can leave a stale SD-side
         * copy of `name` around from before this split existed, or from a
         * name reused while a card was primary -- resolve_existing_path()'s
         * SD-first read order would keep resolving to that stale copy and
         * shadow this fresh internal write. A real SD-preferred write never
         * reaches this branch while a card is mounted, so this is a no-op
         * for recorder.c's callers. */
        if (!prefer_sd && sdcard_acquire()) {
            char sd_path[sizeof(w->path)];
            sd_full_path(sd_path, sizeof(sd_path), name);
            struct stat sdst;
            if (stat(sd_path, &sdst) == 0) unlink(sd_path);
            sdcard_release();
        }
    }

    /* Overwriting an existing file of the same name: remove it first so its
     * old size isn't double-counted against the cap. */
    struct stat st;
    if (stat(w->path, &st) == 0) unlink(w->path);

    if (!sd) {
        size_t used = storage_used_bytes_internal();
        int guard = 64; /* bounded -- never loop forever if the dir is somehow stuck */
        while (used + expected_len > s_cap && guard-- > 0) {
            size_t freed;
            if (!evict_oldest(&freed)) break; /* nothing left to evict */
            used -= freed;
        }
        if (used + expected_len > s_cap) {
            return ESP_ERR_NO_MEM;
        }
        if (growing) w->budget = s_cap - used;
    }

    FILE *f = fopen(w->path, "wb");
    if (!f) {
        if (w->sd_held) { sdcard_release(); w->sd_held = false; }
        return ESP_FAIL;
    }
    w->file = f;
    if (w->internal) open_add(w->path);
    return ESP_OK;
}

esp_err_t storage_write_begin(const char *name, size_t expected_len, storage_writer_t *w)
{
    return write_begin_ex(name, expected_len, true, false, w);
}

esp_err_t storage_write_begin_growing(const char *name, size_t first_len, storage_writer_t *w)
{
    return write_begin_ex(name, first_len, true, true, w);
}

esp_err_t storage_write_begin_local(const char *name, size_t expected_len, storage_writer_t *w)
{
    return write_begin_ex(name, expected_len, false, false, w);
}

static int64_t s_pieces_us;   /* time spent writing the earlier pieces of the upload in progress */

esp_err_t storage_write_continue(const char *name, size_t offset, bool on_sd, storage_writer_t *w, size_t *have)
{
    memset(w, 0, sizeof(*w));
    if (on_sd && !sdcard_acquire()) return ESP_ERR_INVALID_STATE;
    w->sd_held = on_sd;
    w->internal = !on_sd;
    if (on_sd) sd_full_path(w->path, sizeof(w->path), name);
    else       full_path(w->path, sizeof(w->path), name);
    struct stat st;
    *have = stat(w->path, &st) == 0 ? (size_t)st.st_size : 0;
    esp_err_t err = *have == offset ? ESP_OK : ESP_ERR_INVALID_SIZE;
    FILE *f = err == ESP_OK ? fopen(w->path, "ab") : NULL;
    if (!f) {
        if (on_sd) { sdcard_release(); w->sd_held = false; }
        return err == ESP_OK ? ESP_FAIL : err;
    }
    w->file = f;
    w->bytes = (uint32_t)offset;
    w->us = s_pieces_us;
    if (w->internal) open_add(w->path);
    return ESP_OK;
}

esp_err_t storage_write_chunk(storage_writer_t *w, const void *data, size_t len)
{
    if (!w->file) return ESP_ERR_INVALID_STATE;
    while (w->budget && w->bytes + len > w->budget) {   /* a growing file reached the free space */
        size_t freed;
        if (!evict_oldest(&freed)) return ESP_ERR_NO_MEM;
        w->budget += freed;
    }
    int64_t t0 = w->internal ? esp_timer_get_time() : 0;
    size_t written = fwrite(data, 1, len, (FILE *)w->file);
    if (w->internal) { w->us += esp_timer_get_time() - t0; w->bytes += (uint32_t)written; }
    return (written == len) ? ESP_OK : ESP_FAIL;
}

static void writer_drop_sd(storage_writer_t *w)
{
    if (w->sd_held) {
        sdcard_release();
        w->sd_held = false;
    }
}

/* Bumped by anything that adds, changes or removes a file, so a caller that
 * remembers something about the files (the web UI's list of installed
 * languages) knows when to look again. */
static volatile uint32_t s_generation;
uint32_t storage_generation(void) { return s_generation; }

esp_err_t storage_write_end(storage_writer_t *w)
{
    if (!w->file) return ESP_ERR_INVALID_STATE;
    s_generation++;
    int64_t t0 = w->internal ? esp_timer_get_time() : 0;
    int rc = fclose((FILE *)w->file);
    if (w->internal) {
        w->us += esp_timer_get_time() - t0;
        if (w->more) s_pieces_us = w->us;
        else if (rc == 0 && w->bytes >= 64 * 1024 && w->us > 0) {
            s_write_kbs = (w->bytes / 1024.0f) / (w->us / 1e6f);
            if (s_write_kbs < SLOW_WRITE_KBS) ESP_LOGW(TAG, "internal storage wrote %u KB at %.0f KB/s: slow (out of clean space; it is tidied while the phones are idle)",
                                                      (unsigned)(w->bytes / 1024), s_write_kbs);
        }
    }
    w->file = NULL;
    open_remove(w->path);
    writer_drop_sd(w);
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

void storage_write_abort(storage_writer_t *w)
{
    if (w->file) {
        fclose((FILE *)w->file);
        w->file = NULL;
    }
    if (w->path[0]) unlink(w->path);
    open_remove(w->path);
    writer_drop_sd(w);
}

esp_err_t storage_write(const char *name, const void *data, size_t len)
{
    storage_writer_t w;
    esp_err_t err = storage_write_begin(name, len, &w);
    if (err != ESP_OK) return err;
    err = storage_write_chunk(&w, data, len);
    if (err != ESP_OK) {
        storage_write_abort(&w);
        return err;
    }
    return storage_write_end(&w);
}

esp_err_t storage_read(const char *name, void *buf, size_t buf_len, size_t *out_len)
{
    char path[288];
    FILE *f = NULL;
    bool sd = sdcard_acquire();
    if (resolve_existing_path(name, path, sizeof(path), sd)) {
        f = fopen(path, "rb");
    } else if (s_bundled_mounted) {
        bundled_path(path, sizeof(path), name);
        f = fopen(path, "rb");
    }
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (f) {
        size_t n = fread(buf, 1, buf_len, f);
        fclose(f);
        if (out_len) *out_len = n;
        err = ESP_OK;
    }
    if (sd) sdcard_release();
    return err;
}

/* Looking up a name that isn't in writable storage costs ~225 ms on the flash
 * filesystem (it has to walk its whole index to be sure), and nearly every
 * built-in clip (the spoken digits, the operator prompt) is a name that isn't
 * there: it lives in the bundled partition. Remembering the miss until
 * something is written or deleted makes the second and later opens of those
 * clips fast. */
#define NEG_CACHE_N 24
static struct { char name[STORAGE_MAX_NAME]; uint32_t gen; bool sd; bool used; } s_neg[NEG_CACHE_N];
static int s_neg_next;
static portMUX_TYPE s_neg_mux = portMUX_INITIALIZER_UNLOCKED;

static bool neg_known(const char *name, uint32_t gen, bool sd)
{
    bool hit = false;
    portENTER_CRITICAL(&s_neg_mux);
    for (int i = 0; i < NEG_CACHE_N && !hit; i++) {
        hit = s_neg[i].used && s_neg[i].gen == gen && s_neg[i].sd == sd && strcmp(s_neg[i].name, name) == 0;
    }
    portEXIT_CRITICAL(&s_neg_mux);
    return hit;
}

static void neg_remember(const char *name, uint32_t gen, bool sd)
{
    if (strlen(name) >= STORAGE_MAX_NAME) return;
    portENTER_CRITICAL(&s_neg_mux);
    int i = s_neg_next;
    s_neg_next = (s_neg_next + 1) % NEG_CACHE_N;
    strcpy(s_neg[i].name, name);
    s_neg[i].gen = gen;
    s_neg[i].sd = sd;
    s_neg[i].used = true;
    portEXIT_CRITICAL(&s_neg_mux);
}

bool storage_has_own(const char *name)
{
    char path[288];
    bool sd = sdcard_acquire();
    bool found = resolve_existing_path(name, path, sizeof(path), sd);
    if (sd) sdcard_release();
    return found;
}

storage_where_t storage_where(const char *name, size_t *size)
{
    char path[288];
    struct stat st;
    storage_where_t where = STORAGE_WHERE_NONE;
    bool sd = sdcard_acquire();
    if (resolve_existing_path(name, path, sizeof(path), sd)) {
        where = on_sd(path) ? STORAGE_WHERE_SD : STORAGE_WHERE_INTERNAL;
    } else if (s_bundled_mounted) {
        bundled_path(path, sizeof(path), name);
        if (path_exists(path)) where = STORAGE_WHERE_BUNDLED;
    }
    if (size) *size = (where != STORAGE_WHERE_NONE && stat(path, &st) == 0) ? (size_t)st.st_size : 0;
    if (sd) sdcard_release();
    return where;
}

esp_err_t storage_read_open(const char *name, storage_reader_t *r)
{
    /* Writable storage first (primary backend, then the other one -- see
     * resolve_existing_path()), so an upload/recording of the same name
     * overrides a bundled default without a rebuild. */
    char path[288];
    FILE *f = NULL;
    r->file = NULL;
    r->sd_held = false;
    bool sd = sdcard_acquire();
    uint32_t gen = s_generation;
    bool known_absent = s_bundled_mounted && neg_known(name, gen, sd);
    if (!known_absent && resolve_existing_path(name, path, sizeof(path), sd)) {
        f = fopen(path, "rb");
    } else if (s_bundled_mounted) {
        if (!known_absent) neg_remember(name, gen, sd);
        bundled_path(path, sizeof(path), name);
        f = fopen(path, "rb");
    }
    /* Keep holding the card only while a file on it stays open. */
    if (sd && !(f && on_sd(path))) {
        sdcard_release();
        sd = false;
    }
    if (!f) return ESP_ERR_NOT_FOUND;
    r->file = f;
    r->sd_held = sd;
    return ESP_OK;
}

esp_err_t storage_read_seek(storage_reader_t *r, size_t offset)
{
    if (!r->file) return ESP_ERR_INVALID_STATE;
    return (fseek((FILE *)r->file, (long)offset, SEEK_SET) == 0) ? ESP_OK : ESP_FAIL;
}

/* Total size of an already-open reader -- for callers (webui.c's
 * media_handler(), HTTP Range support) that need the size of exactly the
 * file storage_read_open() actually opened, not a second, separately-
 * resolved lookup that could disagree with it. Restores the read position
 * to wherever it was before this call. 0 on error/not open. */
size_t storage_read_size(storage_reader_t *r)
{
    if (!r->file) return 0;
    FILE *f = (FILE *)r->file;
    long cur = ftell(f);
    if (fseek(f, 0, SEEK_END) != 0) return 0;
    long end = ftell(f);
    fseek(f, cur, SEEK_SET);
    return (end > 0) ? (size_t)end : 0;
}

size_t storage_read_chunk(storage_reader_t *r, void *buf, size_t len)
{
    if (!r->file) return 0;
    return fread(buf, 1, len, (FILE *)r->file);
}

void storage_read_close(storage_reader_t *r)
{
    if (r->file) {
        fclose((FILE *)r->file);
        r->file = NULL;
    }
    if (r->sd_held) {
        sdcard_release();
        r->sd_held = false;
    }
}

esp_err_t storage_delete(const char *name)
{
    char path[288];
    bool sd = sdcard_acquire();
    if (!resolve_existing_path(name, path, sizeof(path), sd)) {
        if (sd) sdcard_release();
        ESP_LOGW(TAG, "delete '%s': not found on any backend", name);
        return ESP_ERR_NOT_FOUND;
    }
    int rc = unlink(path);
    if (sd) sdcard_release();
    s_generation++;
    if (rc == 0) return ESP_OK;
    /* Log the real errno -- collapsing every unlink() failure into
     * ESP_ERR_NOT_FOUND (the old behavior) hid whatever the actual SPIFFS/
     * VFS error was, which made this impossible to diagnose from the webui
     * alone (it only ever reports the same generic "not found" either way). */
    ESP_LOGW(TAG, "delete '%s' (%s): unlink failed, errno=%d (%s)",
             name, path, errno, strerror(errno));
    return ESP_FAIL;
}

esp_err_t storage_patch(const char *name, size_t offset, const void *data, size_t len)
{
    s_generation++;
    char path[288];
    bool sd = sdcard_acquire();
    FILE *f = resolve_existing_path(name, path, sizeof(path), sd) ? fopen(path, "r+b") : NULL;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (f) {
        err = ESP_OK;
        if (fseek(f, (long)offset, SEEK_SET) != 0 || fwrite(data, 1, len, f) != len) {
            err = ESP_FAIL;
        }
        fclose(f);
    }
    if (sd) sdcard_release();
    return err;
}

/* The newest max_entries files in mount, newest first. A directory holding
 * more than that keeps the newest ones -- never an arbitrary readdir-order
 * subset, which used to hide (and, through the web UI's existence checks,
 * 404) recent recordings once a card held more than 64 files. */
static size_t list_dir(const char *mount, storage_entry_t *out, size_t max_entries)
{
    if (max_entries == 0) return 0;
    DIR *d = opendir(mount);
    if (!d) return 0;
    /* Only the times are kept for sorting (a whole struct stat is 88 bytes,
     * which made a 100-file listing cost 8.8 KB of heap). */
    time_t *mtimes = malloc(max_entries * sizeof(time_t));
    if (!mtimes) {
        closedir(d);
        return 0;
    }

    struct dirent *de;
    char path[288];
    struct stat st;
    size_t n = 0;
    while ((de = readdir(d)) != NULL) {
        /* Only plain files: a card that's been in a Mac or a PC carries
         * folders (.Spotlight-V100, .fseventsd, System Volume Information)
         * and hidden "._name" files, none of which are recordings or clips. */
        if (de->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", mount, de->d_name);
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        size_t slot;
        if (n < max_entries) {
            slot = n++;
        } else {
            /* Full: replace the oldest kept entry if this one is newer. */
            slot = 0;
            for (size_t i = 1; i < n; i++) {
                if (mtimes[i] < mtimes[slot]) slot = i;
            }
            if (st.st_mtime <= mtimes[slot]) continue;
        }
        mtimes[slot] = st.st_mtime;
        strlcpy(out[slot].name, de->d_name, sizeof(out[slot].name));
        out[slot].size = (size_t)st.st_size;
    }
    closedir(d);

    /* Insertion sort, newest first -- a fresh 211 message or a just-uploaded
     * clip is what you're looking for, so it belongs at the top. */
    for (size_t i = 1; i < n; i++) {
        time_t key_t = mtimes[i];
        storage_entry_t key = out[i];
        int j = (int)i - 1;
        while (j >= 0 && mtimes[j] < key_t) {
            mtimes[j + 1] = mtimes[j];
            out[j + 1] = out[j];
            j--;
        }
        mtimes[j + 1] = key_t;
        out[j + 1] = key;
    }
    free(mtimes);
    return n;
}

size_t storage_list_internal(storage_entry_t *out, size_t max_entries)
{
    return list_dir(MOUNT_POINT, out, max_entries);
}

size_t storage_list_sd(storage_entry_t *out, size_t max_entries)
{
    if (!sdcard_acquire()) return 0;
    size_t n = list_dir(SD_MOUNT_POINT, out, max_entries);
    sdcard_release();
    return n;
}

size_t storage_list(storage_entry_t *out, size_t max_entries)
{
    return sdcard_mounted() ? storage_list_sd(out, max_entries) : storage_list_internal(out, max_entries);
}

size_t storage_list_bundled(storage_entry_t *out, size_t max_entries)
{
    if (!s_bundled_mounted) return 0;
    return list_dir(BUNDLED_MOUNT_POINT, out, max_entries);
}
