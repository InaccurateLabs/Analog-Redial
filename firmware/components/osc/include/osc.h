/*
 * osc.h — Open Sound Control over UDP, for show and music software
 * (TouchDesigner, Max/MSP, QLab, Ableton, lighting desks): the same phone
 * events Home Assistant gets go out as OSC messages, and, if allowed, a few
 * commands come back (ring a line, ring and play a clip, fire a pin code).
 *
 * Off by default (Settings -> OSC). Off, it costs nothing but its saved
 * settings: no socket, no task. On: one UDP socket and one 3 KB task.
 *
 * Sent to <host>:<port> (line numbers are 1-based, as on the web page):
 *   /redial/line<N>/hook       i  1 off the hook, 0 hung up
 *   /redial/line<N>/<event>    s  detail ("" if none): offhook, onhook, dial,
 *                                 wrong_number, ring, answering_machine,
 *                                 recording, timer, alarm, coin
 *   /redial/<event>            s  an event with no line (line < 0)
 *   /redial/test               s  this board's name (osc_send_test())
 *   /redial/pong               s  this board's name (answer to /redial/ping)
 *
 * Accepted on <listen port>, only with "Accept commands" on and only from
 * the host above:
 *   /redial/line<N>/ring       i  ring the bell for i seconds (0 = 4 s, max
 *                                 15); refused unless the line is idle and
 *                                 hung up, and during quiet hours
 *   /redial/line<N>/ringclip   s  ring, and play this clip to whoever answers
 *   /redial/pin/<code>         -  run a dial-plan pin action (Dial codes)
 *   /redial/ping               -  answers /redial/pong
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OSC_HOST_MAX 64

typedef struct {
    bool     enabled;
    char     host[OSC_HOST_MAX];   /* where events go: an IP address or a DNS name */
    uint16_t port;                 /* its OSC port (TouchDesigner's OSC In default: 10000) */
    uint16_t listen_port;          /* this board's port for commands */
    bool     accept;               /* take commands (from `host` only) */
} osc_cfg_t;

typedef struct {
    uint32_t sent, send_failed, received, refused;
    char     last_sent[48];        /* OSC address of the last message out */
    char     last_received[48];    /* ... and in */
    char     dest[16];             /* host resolved to, "" if not yet */
} osc_stats_t;

/* Loads the settings; starts if enabled. */
void osc_init(void);

osc_cfg_t osc_get(void);
/* Saves and applies (stops and restarts the socket). ESP_ERR_INVALID_ARG for
 * an empty host or a zero port while enabled. */
esp_err_t osc_set(const osc_cfg_t *c);

osc_stats_t osc_stats(void);

/* Sends /redial/test with the board's name, for the settings page. */
esp_err_t osc_send_test(void);

#ifdef __cplusplus
}
#endif
