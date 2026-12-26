#pragma once
static inline void vTaskDelay(unsigned t) { (void)t; }
#define tskIDLE_PRIORITY 0
#define pdPASS 1
/* Runs the task to its end at once. */
static inline int xTaskCreate(void (*f)(void *), const char *n, unsigned st, void *a, int p, void *h)
{ (void)n; (void)st; (void)p; (void)h; f(a); return pdPASS; }
static inline void vTaskDelete(void *h) { (void)h; }
