/* Host-test stand-in: aec.c's memory-job tracking reads the since-boot minimum. */
#pragma once
#include <stdint.h>
static inline uint32_t esp_get_minimum_free_heap_size(void) { return 100000; }
static inline uint32_t esp_get_free_heap_size(void) { return 100000; }
