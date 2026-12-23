#include "flashbench.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "storage.h"

static const char *TAG = "flashbench";

#define SECTOR        4096u
#define BENCH_SECTORS 32u                 /* 128 KB */
#define READ_BYTES    (512u * 1024u)
#define SLOT_MIN      0x300000u           /* only slots this large have an unused tail */

/* A good chip erases a sector in 20-60 ms. The slow ones seen so far take 150-300 ms. */
#define ERASE_SLOW_MS 100.0f
/* Writing a file in 2 KB pieces (the voice pack download) runs at 150-200 KB/s on a tidy file system,
 * 13 KB/s on payphone and maxphone, whose chips test as fast. */
#define FILE_TEST_BYTES (192u * 1024u)
#define FILE_CHUNK      2048u
#define FILE_SLOW_KBS   60.0f

static const char *maker_name(uint8_t id)
{
    switch (id) {
    case 0xEF: return "Winbond";
    case 0xC8: return "GigaDevice";
    case 0x68: return "Boya";
    case 0x85: return "Puya";
    case 0x0B: return "XTX";
    case 0xC2: return "Macronix";
    case 0x20: return "XMC";
    case 0x5E: return "Zbit";
    case 0xA1: return "Fudan";
    case 0x1C: return "EON";
    case 0x9D: return "ISSI";
    default:   return "unknown";
    }
}

esp_err_t flashbench_run(flashbench_result_t *r)
{
    memset(r, 0, sizeof(*r));
    esp_flash_read_id(NULL, &r->jedec);
    r->maker = maker_name((uint8_t)(r->jedec >> 16));

    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *p = esp_ota_get_next_update_partition(NULL);
    if (!run || !p || p == run || p->size < SLOT_MIN) return ESP_ERR_NOT_SUPPORTED;
    uint32_t base = p->size - BENCH_SECTORS * SECTOR;

    uint8_t *buf = malloc(SECTOR);
    if (!buf) return ESP_ERR_NO_MEM;
    for (uint32_t i = 0; i < SECTOR; i++) buf[i] = (uint8_t)(i * 31u + 7u);

    int64_t erase_total = 0, erase_max = 0, write_total = 0;
    esp_err_t err = ESP_OK;
    /* Erasing a blank sector takes no time worth timing, so write the area first: then the timed erase
     * has data to remove, as it does in use. */
    err = esp_partition_erase_range(p, base, BENCH_SECTORS * SECTOR);
    for (uint32_t s = 0; s < BENCH_SECTORS && err == ESP_OK; s++) err = esp_partition_write(p, base + s * SECTOR, buf, SECTOR);
    for (uint32_t s = 0; s < BENCH_SECTORS && err == ESP_OK; s++) {
        int64_t t0 = esp_timer_get_time();
        err = esp_partition_erase_range(p, base + s * SECTOR, SECTOR);
        int64_t d = esp_timer_get_time() - t0;
        erase_total += d;
        if (d > erase_max) erase_max = d;
    }
    for (uint32_t s = 0; s < BENCH_SECTORS && err == ESP_OK; s++) {
        int64_t t0 = esp_timer_get_time();
        err = esp_partition_write(p, base + s * SECTOR, buf, SECTOR);
        write_total += esp_timer_get_time() - t0;
    }
    r->verified = err == ESP_OK;
    uint8_t *rb = malloc(SECTOR);
    for (uint32_t s = 0; s < BENCH_SECTORS && err == ESP_OK && rb; s++) {
        if (esp_partition_read(p, base + s * SECTOR, rb, SECTOR) != ESP_OK || memcmp(rb, buf, SECTOR) != 0) r->verified = false;
    }
    free(rb);
    /* Read speed from the running image (read only, harmless), which is bigger than the test area. */
    int64_t read_total = 0;
    uint32_t got = 0;
    for (; got < READ_BYTES && err == ESP_OK; got += SECTOR) {
        int64_t t0 = esp_timer_get_time();
        err = esp_partition_read(run, got, buf, SECTOR);
        read_total += esp_timer_get_time() - t0;
    }
    /* Leave the scratch area erased, as it was. */
    esp_partition_erase_range(p, base, BENCH_SECTORS * SECTOR);
    free(buf);
    if (err != ESP_OK) return err;

    r->erase_ms_avg = erase_total / 1000.0f / BENCH_SECTORS;
    r->erase_ms_max = erase_max / 1000.0f;
    r->write_kbs = write_total ? (BENCH_SECTORS * 4.0f) / (write_total / 1e6f) : 0;
    r->read_kbs = read_total ? (got / 1024.0f) / (read_total / 1e6f) : 0;
    /* The same writes the voice pack download makes, through the storage layer: finds a slow file system. */
    r->slow_part = "";
    storage_writer_t w;
    uint8_t *chunk = malloc(FILE_CHUNK);
    if (chunk && storage_cap_bytes_internal() && storage_free_bytes_internal() > 4 * FILE_TEST_BYTES &&
        storage_write_begin_local("flashbench.tmp", FILE_TEST_BYTES, &w) == ESP_OK) {
        memset(chunk, 0x5A, FILE_CHUNK);
        int64_t t0 = esp_timer_get_time();
        bool ok = true;
        for (uint32_t off = 0; off < FILE_TEST_BYTES && ok; off += FILE_CHUNK) {
            ok = storage_write_chunk(&w, chunk, FILE_CHUNK) == ESP_OK;
            if (esp_timer_get_time() - t0 > 30 * 1000000LL) break;   /* a hopeless one: stop at 30 s */
        }
        int64_t dt = esp_timer_get_time() - t0;
        storage_write_end(&w);
        storage_delete("flashbench.tmp");
        if (ok && dt > 0) r->file_write_kbs = (FILE_TEST_BYTES / 1024.0f) / (dt / 1e6f);
    }
    free(chunk);
    bool chip_slow = r->erase_ms_avg >= ERASE_SLOW_MS;
    bool fs_slow = r->file_write_kbs > 0 && r->file_write_kbs < FILE_SLOW_KBS;
    r->verdict = (chip_slow || fs_slow) ? "slow but working" : "good";
    if (chip_slow) r->slow_part = "the flash chip";
    else if (fs_slow) r->slow_part = "the file system";
    ESP_LOGI(TAG, "erase %.1f ms/sector, write %.0f KB/s, read %.0f KB/s", r->erase_ms_avg, r->write_kbs, r->read_kbs);
    return ESP_OK;
}

void flashbench_format(const flashbench_result_t *r, char *out, size_t cap)
{
    char file[32] = "";
    if (r->file_write_kbs > 0) snprintf(file, sizeof(file), ", file write %.0f KB/s", r->file_write_kbs);
    char why[40] = "";
    if (r->slow_part && r->slow_part[0]) snprintf(why, sizeof(why), " (%s)", r->slow_part);
    snprintf(out, cap, "flash %s 0x%06X: erase %.0f ms/sector (worst %.0f), write %.0f KB/s, read %.0f KB/s%s%s: %s%s",
             r->maker, (unsigned)r->jedec, r->erase_ms_avg, r->erase_ms_max, r->write_kbs, r->read_kbs, file,
             r->verified ? "" : " (DATA MISMATCH)", r->verdict ? r->verdict : "?", why);
}
