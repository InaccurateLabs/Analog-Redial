#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
/* Host test: a real clock, so the test can report what the filter costs here. */
static inline int64_t esp_timer_get_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
/* The buffer-restore retry timer: never fires in the host test. */
typedef struct esp_timer *esp_timer_handle_t;
typedef struct { void (*callback)(void *); void *arg; const char *name; } esp_timer_create_args_t;
static inline int esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *h)
{ (void)a; *h = (esp_timer_handle_t)1; return 0; }
static inline bool esp_timer_is_active(esp_timer_handle_t h) { (void)h; return false; }
static inline int esp_timer_start_once(esp_timer_handle_t h, uint64_t us) { (void)h; (void)us; return 0; }
