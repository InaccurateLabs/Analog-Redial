/* Host test stand-in: aec.c waits for a frame in flight with vTaskDelay(); on the host that's a no-op. */
#pragma once
#include <stdint.h>
typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
