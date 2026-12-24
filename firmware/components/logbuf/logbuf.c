#include "logbuf.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include <stdarg.h>
#include <stdio.h>
#include "sdkconfig.h"
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#endif

#define LOGBUF_SIZE 8192

static char             s_buf[LOGBUF_SIZE];
static size_t           s_head;   /* next write position, wraps */
static size_t           s_filled; /* valid bytes in s_buf, caps at LOGBUF_SIZE */
static portMUX_TYPE      s_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t   s_orig;

static int logbuf_vprintf(const char *fmt, va_list args)
{
    char line[256];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);

    if (n > 0) {
        size_t len = ((size_t)n < sizeof(line)) ? (size_t)n : sizeof(line) - 1;
        portENTER_CRITICAL(&s_mux);
        for (size_t i = 0; i < len; i++) {
            s_buf[s_head] = line[i];
            s_head = (s_head + 1) % LOGBUF_SIZE;
            if (s_filled < LOGBUF_SIZE) s_filled++;
        }
        portEXIT_CRITICAL(&s_mux);
    }

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    /* The console is the native USB port. With no computer on it (a phone
     * charger or battery pack), nothing ever drains it, so don't write to it:
     * the log still lands in the ring above. */
    if (!usb_serial_jtag_is_connected()) return n;
#endif
    return s_orig ? s_orig(fmt, args) : vprintf(fmt, args);
}

/* Heap low-water marks: every 200 ms, if the lowest free internal RAM since boot has dropped by 2 KB or more
 * since the last report, log it. The marks catch dips shorter than the sampling, and the line's place among the
 * other log lines (a call starting, a page served, a TLS fetch) says what was running. */
static size_t s_reported_low = (size_t)-1;

static void heap_watch_cb(void *arg)
{
    (void)arg;
    size_t low = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    if (low + 2048 > s_reported_low) return;
    s_reported_low = low;
    ESP_LOGW("heapwatch", "lowest free RAM so far %u B (now %u B free, largest block %u B)", (unsigned)low,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

void logbuf_init(void)
{
    s_orig = esp_log_set_vprintf(logbuf_vprintf);
    static esp_timer_handle_t t;
    const esp_timer_create_args_t a = { .callback = heap_watch_cb, .name = "heapwatch" };
    if (esp_timer_create(&a, &t) == ESP_OK) esp_timer_start_periodic(t, 200000);
}

size_t logbuf_snapshot(char *out, size_t out_len)
{
    if (out_len == 0) return 0;

    portENTER_CRITICAL(&s_mux);
    size_t filled = s_filled;
    size_t start = (filled < LOGBUF_SIZE) ? 0 : s_head; /* oldest byte position */
    size_t n = filled;
    if (n > out_len - 1) {
        /* buffer bigger than caller's out -- keep the most recent bytes */
        size_t skip = n - (out_len - 1);
        start = (start + skip) % LOGBUF_SIZE;
        n = out_len - 1;
    }
    for (size_t i = 0; i < n; i++) {
        out[i] = s_buf[(start + i) % LOGBUF_SIZE];
    }
    portEXIT_CRITICAL(&s_mux);

    out[n] = '\0';
    return n;
}
