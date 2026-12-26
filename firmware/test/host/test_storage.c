/* Which recordings storage.c deletes to make room, and when: a recording that
 * grows (storage_write_begin_growing()) must delete no more than it needs, never
 * itself, another file being written, or a clip. Runs on a scratch directory. */
#include "storage_under_test.c"
#include <assert.h>
#include <time.h>
#include <utime.h>

static char buf[10000];

static void put(const char *name, size_t size, int age)   /* age: bigger = older */
{
    char p[300];
    snprintf(p, sizeof(p), "%s/%s", MOUNT_POINT, name);
    FILE *f = fopen(p, "wb");
    assert(f);
    for (size_t n = 0; n < size; n += 1000) fwrite(buf, 1, 1000, f);
    fclose(f);
    struct utimbuf t = { 2000000000 - age * 1000, 2000000000 - age * 1000 };
    utime(p, &t);
}
static bool there(const char *name)
{
    char p[300];
    snprintf(p, sizeof(p), "%s/%s", MOUNT_POINT, name);
    struct stat st;
    return stat(p, &st) == 0;
}
static void reset(void) { assert(system("rm -rf " MOUNT_POINT " && mkdir " MOUNT_POINT) == 0); }

/* Three messages and a clip: 100 KB each, about 100 KB free of 500 KB. */
static void fill(void)
{
    reset();
    put("rec_a.wav", 100000, 5);
    put("voicemail_b.wav", 100000, 4);
    put("rec_c.wav", 100000, 3);
    put("song.wav", 100000, 9);      /* the oldest of all, and never evicted */
}
static size_t grow(storage_writer_t *w, size_t want, esp_err_t *err)
{
    size_t n = 0;
    *err = ESP_OK;
    while (n < want && (*err = storage_write_chunk(w, buf, 1000)) == ESP_OK) n += 1000;
    return n;
}

static int ok_calls;                       /* the phone is picked up after this many checks */
static bool on_hook(void) { return ok_calls-- > 0; }

static void test_tidy(void)
{
    storage_writer_t w;
    reset();
    shim_dirty = 2000000; shim_clean = 0;
    ok_calls = 0;                                       /* phone in use: nothing starts */
    storage_tidy_poll(on_hook);
    assert(shim_gc_runs == 0);
    ok_calls = 1000; shim_heap = 20000;                 /* short of memory: nothing starts */
    storage_tidy_poll(on_hook);
    assert(shim_gc_runs == 0);
    shim_heap = 100000;
    assert(storage_write_begin_local("a.wav", 100, &w) == ESP_OK);   /* a file is being written: not now */
    storage_tidy_poll(on_hook);
    assert(shim_gc_runs == 0);
    assert(storage_write_end(&w) == ESP_OK);
    ok_calls = 11;                                      /* picked up partway: stops there, carries on later */
    storage_tidy_poll(on_hook);
    assert(shim_gc_runs == 10 && !s_tidying);
    ok_calls = 1000;
    storage_tidy_poll(on_hook);
    assert(shim_clean == TIDY_BYTES);
    int runs = shim_gc_runs;
    storage_tidy_poll(on_hook);                         /* nothing changed since: nothing to do */
    assert(shim_gc_runs == runs);
    shim_clean -= 100000 / 2048 * 2048;                 /* a recording used some of it */
    assert(storage_write_begin_local("b.wav", 100, &w) == ESP_OK && storage_write_end(&w) == ESP_OK);
    ok_calls = 1000;
    storage_tidy_poll(on_hook);
    assert(shim_clean == TIDY_BYTES);
    shim_clean = 0; shim_dirty = 0;                     /* nothing left to clean: ends, and doesn't try again */
    assert(storage_delete("b.wav") == ESP_OK);
    storage_tidy_poll(on_hook);
    assert(s_tidied_gen == s_generation);
}

int main(void)
{
    storage_writer_t w, w2;
    esp_err_t err;
    s_cap = 500000;

    fill();                                             /* short: deletes nothing */
    assert(storage_write_begin_growing("rec_new.wav", 50000, &w) == ESP_OK);
    assert(grow(&w, 40000, &err) == 40000);
    assert(storage_write_end(&w) == ESP_OK);
    assert(there("rec_a.wav") && there("voicemail_b.wav") && there("rec_c.wav") && there("rec_new.wav"));

    fill();                                             /* longer than the free space: only the oldest goes */
    assert(storage_write_begin_growing("rec_new.wav", 50000, &w) == ESP_OK);
    assert(grow(&w, 150000, &err) == 150000);
    assert(!there("rec_a.wav") && there("voicemail_b.wav") && there("rec_c.wav") && there("song.wav"));
    assert(storage_write_end(&w) == ESP_OK);

    fill();                                             /* endless: stops, and what was written is kept */
    assert(storage_write_begin_growing("rec_new.wav", 50000, &w) == ESP_OK);
    size_t n = grow(&w, 10000000, &err);
    assert(err == ESP_ERR_NO_MEM && n > 380000 && n <= 400000);
    assert(storage_write_end(&w) == ESP_OK);
    assert(there("rec_new.wav") && there("song.wav") && !there("rec_c.wav"));

    fill();                                             /* two at once: neither deletes the other, however old it looks */
    assert(storage_write_begin_growing("rec_two.wav", 1000, &w2) == ESP_OK);
    assert(grow(&w2, 5000, &err) == 5000);
    put("rec_a.wav", 100000, 5);
    { struct utimbuf t = { 1000, 1000 }; utime(MOUNT_POINT "/rec_two.wav", &t); }
    assert(storage_write_begin_growing("rec_new.wav", 1000, &w) == ESP_OK);
    grow(&w, 10000000, &err);
    assert(err == ESP_ERR_NO_MEM && there("rec_two.wav") && there("rec_new.wav") && there("song.wav"));
    assert(storage_write_end(&w) == ESP_OK && storage_write_end(&w2) == ESP_OK);

    fill();                                             /* a fixed-length write still makes all its room first */
    assert(storage_write_begin("rec_new.wav", 250000, &w) == ESP_OK);
    assert(!there("rec_a.wav") && !there("voicemail_b.wav") && there("rec_c.wav"));
    storage_write_abort(&w);
    assert(!there("rec_new.wav"));
    for (int i = 0; i < OPEN_WRITERS; i++) assert(!s_open_w[i]);   /* nothing left marked as open */

    reset();
    puts("storage: all passed");
    /* A file sent in pieces: each one adds to the end; a piece out of place is refused. */
    reset();
    size_t have = 9;
    assert(storage_write_begin_local("parts.wav", 5000, &w) == ESP_OK);
    w.more = true;
    assert(storage_write_chunk(&w, "abc", 3) == ESP_OK && storage_write_end(&w) == ESP_OK);
    assert(storage_write_continue("parts.wav", 7, false, &w, &have) == ESP_ERR_INVALID_SIZE && have == 3);
    assert(storage_write_continue("nothere.wav", 3, false, &w, &have) == ESP_ERR_INVALID_SIZE && have == 0);
    assert(storage_write_continue("parts.wav", 3, false, &w, &have) == ESP_OK);
    assert(storage_write_chunk(&w, "defg", 4) == ESP_OK && storage_write_end(&w) == ESP_OK);
    char back[16] = {0};
    size_t blen = 0;
    assert(storage_read("parts.wav", back, sizeof(back) - 1, &blen) == ESP_OK && blen == 7 && !strcmp(back, "abcdefg"));

    test_tidy();
    puts("storage tidy: all passed");
    return 0;
}
