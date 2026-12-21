#pragma once
#include <stdbool.h>
#include <stdint.h>
/* Host-test stand-in: no NVS, so every line gets the caller's default delay. */
static inline uint32_t board_aec_delay_get(int line, uint32_t fallback) { (void)line; return fallback; }
#define BOARD_AEC_ON_UNSET 0xFF
/* Nothing saved (0, not BOARD_AEC_ON_UNSET): no line comes back on by itself. */
static inline uint8_t board_aec_on_get(int line) { (void)line; return 0; }
/* Board hardware: not confirmed, so the canceller sets up both lines. */
typedef struct { int num_lines; } board_hw_config_t;
static inline bool board_hw_config_is_set(void) { return false; }
static inline board_hw_config_t board_hw_config_get(void) { board_hw_config_t c = { 2 }; return c; }
