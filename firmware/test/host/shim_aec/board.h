#pragma once
#include <stdint.h>
/* Host-test stand-in: no NVS, so every line gets the caller's default delay. */
static inline uint32_t board_aec_delay_get(int line, uint32_t fallback) { (void)line; return fallback; }
#define BOARD_AEC_ON_UNSET 0xFF
/* Nothing saved (0, not BOARD_AEC_ON_UNSET): no line comes back on by itself. */
static inline uint8_t board_aec_on_get(int line) { (void)line; return 0; }
