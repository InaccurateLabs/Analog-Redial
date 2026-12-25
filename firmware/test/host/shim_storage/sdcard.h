#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
static inline bool sdcard_mounted(void) { return false; }
static inline bool sdcard_acquire(void) { return false; }
static inline void sdcard_release(void) { }
static inline esp_err_t sdcard_capacity(uint64_t *t, uint64_t *f) { *t = *f = 0; return ESP_FAIL; }
