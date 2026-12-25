/*
 * logbuf.h — in-RAM ring buffer tap on esp_log, so recent log output is
 * viewable over HTTP, not just the serial console.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Hooks esp_log_set_vprintf(); console/UART output is unaffected (still
 * chains to whatever vprintf was previously installed), this only taps a
 * copy into the ring buffer. Call once, early in app_main(). */
void logbuf_init(void);

/* Copies the buffer's current contents into `out` (NUL-terminated,
 * truncated to the most recent bytes if `out_len` is smaller than what's
 * buffered). Returns the number of bytes written, excluding the NUL. */
size_t logbuf_snapshot(char *out, size_t out_len);

/* The lowest free RAM of each of the last HEAP_LOW_HOURS hours (about 1.3 KB of static RAM in all). */
#define HEAP_LOW_HOURS 24
#define HEAP_LOW_NOTE  44
typedef struct {
    uint32_t uptime_s;              /* when, in seconds since boot */
    uint32_t free;                  /* bytes free at the lowest point */
    uint32_t largest_block;         /* largest free block just after it */
    char     after[HEAP_LOW_NOTE];  /* the last log line before it: a hint of what was running */
} heap_low_t;
/* hours_ago 0 = this hour since boot. false = nothing recorded for it. */
bool logbuf_heap_low(int hours_ago, heap_low_t *out);

#ifdef __cplusplus
}
#endif
