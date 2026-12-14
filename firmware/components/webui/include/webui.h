/*
 * webui.h — status/log/recordings over esp_http_server.
 *
 * Routes:
 *   GET /              status page (WiFi, uptime, heap, per-line telephony
 *                       state, storage usage)
 *   GET /api/status     same, as JSON
 *   GET /api/log         recent log output (logbuf), text/plain
 *   GET /api/recordings  recordings list (storage), JSON
 *   GET /media/<name>    download a recording
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t webui_start(void);

/* Stop / start the web server again (for the nightly update's download, which
 * needs the server's big task stack as one free block). webui_pause() returns
 * false if it wasn't running; webui_resume() false if it couldn't start. */
bool webui_pause(void);

/* True when memory has run low: below 10 KB at some point since the start, or below 30 KB now. Every page
 * shows a banner then (with what to turn off), and /api/status says "memory_low". */
bool webui_memory_low(void);
bool webui_resume(void);

/* Test only, from the serial console (`webhang`): blocks the web server's
 * task forever, the way the 2026-10-11 freezes looked, so the web server
 * watchdog can be seen restarting the board (~100 s). Needs physical access
 * on purpose: there is no web route for it. */
void webui_debug_hang(void);

#ifdef __cplusplus
}
#endif
