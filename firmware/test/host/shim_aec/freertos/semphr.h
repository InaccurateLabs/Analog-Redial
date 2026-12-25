#pragma once
/* aec.c's one-download-at-a-time lock: not exercised by the canceller's test. */
typedef void *SemaphoreHandle_t;
#define pdTRUE 1
static inline SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void) { return (SemaphoreHandle_t)1; }
static inline void vSemaphoreDelete(SemaphoreHandle_t m) { (void)m; }
static inline int xSemaphoreTakeRecursive(SemaphoreHandle_t m, unsigned t) { (void)m; (void)t; return 1; }
static inline int xSemaphoreGiveRecursive(SemaphoreHandle_t m) { (void)m; return 1; }
static inline void *xSemaphoreGetMutexHolder(SemaphoreHandle_t m) { (void)m; return 0; }
