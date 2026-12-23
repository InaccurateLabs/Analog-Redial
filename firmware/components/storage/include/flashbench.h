/*
 * flashbench.h -- how fast is this board's flash? (bench bring-up, and "why is the voice pack download slow")
 *
 * Some modules, mostly cheap clones, have flash chips that erase a sector in 150-300 ms where a good one
 * takes 20-50 ms. They work, but writing the 1 MB voice pack takes over a minute instead of five seconds.
 * flashbench_run() measures it on the chip itself: the erase time of 32 sectors (4 KB each), writing them,
 * and reading 512 KB back, in a scratch area at the end of the app slot that isn't running (the image is
 * 2.5 MB of its 3.5 MB, so nothing of value is there; skipped on a board whose slots are smaller).
 * Run it with every phone idle: erasing stops the Wi-Fi and the audio for a moment, for about a second on a
 * good chip and up to ten on a slow one.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t jedec;          /* manufacturer << 16 | type << 8 | capacity code */
    const char *maker;       /* "Winbond", "GigaDevice", ... or "unknown" */
    float    erase_ms_avg;   /* per 4 KB sector */
    float    erase_ms_max;
    float    write_kbs;      /* KB/s, programming only (the sectors were just erased) */
    float    read_kbs;       /* KB/s */
    float    file_write_kbs; /* KB/s writing a file the way the voice pack download does (SPIFFS on top), 0 = not tested */
    bool     verified;       /* what was written read back the same */
    const char *verdict;     /* "good" or "slow but working" */
    const char *slow_part;   /* "" if good; "the flash chip" or "the file system" */
} flashbench_result_t;

/* ESP_ERR_NOT_SUPPORTED if there's no safe scratch area on this board. */
esp_err_t flashbench_run(flashbench_result_t *r);

/* One line: "flash Winbond 0xEF4018: erase 28 ms/sector (worst 45), write 210 KB/s, read 2100 KB/s: good". */
void flashbench_format(const flashbench_result_t *r, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
