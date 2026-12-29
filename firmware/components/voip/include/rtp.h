/*
 * rtp.h — RTP/G.711 media session, bridged to a phone line's audio.
 *
 * One session per line while a call is up:
 *   uplink   (phone -> net): audio_rx_read() 48k -> decimate 8k -> µ-law -> RTP
 *   downlink (net -> phone): RTP -> jitter buffer (jitbuf.h: reordering, loss
 *                            concealment) -> every 20 ms µ-law -> upsample 48k
 *                            -> audio_ext_write()
 *
 * The SIP layer (voip.c) picks the local port, advertises it in SDP, learns
 * the remote ip:port from the answer, then calls rtp_start().
 */
#pragma once

#include "esp_err.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed local RTP port per line, advertised in our SDP offer/answer. */
uint16_t rtp_local_port(int line);

/* Bind rtp_local_port(line) and stream to remote_ip:remote_port. Spawns the
 * tx/rx tasks. Idempotent-ish: call rtp_stop() first if already running. */
esp_err_t rtp_start(int line, const char *remote_ip, uint16_t remote_port);

/* Network calls started since boot, on any line: changes when a new one begins. */
uint32_t rtp_calls_started(void);

/* Call-quality counters for one line: live while a call is up, otherwise the
 * last call's (all zero before the first). Loss/late are from RTP sequence
 * numbers; jitter is the RFC 3550 estimate; max_gap_ms is the longest wait
 * between two arriving packets (20 is perfect; 100+ is an audible hole). */
typedef struct {
    bool     active;
    uint32_t duration_s;
    uint32_t rx_pkts, rx_lost, rx_late;
    uint32_t rx_gaps60;        /* gaps between packets over 60 ms */
    uint32_t rx_max_gap_ms;
    uint32_t jitter_us;
    uint32_t dl_drops;         /* frames the engine's playback buffer could not take in full */
    uint32_t rx_stray;         /* packets from a source other than the call's, dropped */
    /* From the far end's RTCP reports: how our audio arrives there. */
    uint32_t rtcp_rx;          /* reports received (0: none, the rest unknown) */
    int32_t  far_lost;         /* packets of ours it lost, cumulative */
    uint8_t  far_fraction;     /* lost lately, /256 */
    uint32_t far_jitter_us;
    int32_t  rtt_ms;           /* round trip; -1 = unknown */
    /* Playout (jitter) buffer: rx_late above counts packets out of order,
     * which it still plays if they come in time; too_late those it couldn't. */
    uint16_t jb_delay_ms;      /* playout delay now (at the end: last) */
    uint16_t jb_max_delay_ms;
    uint32_t concealed_ms;     /* audio made up for gaps in the stream (lost or late packets) */
    uint32_t jb_dropped;       /* frames skipped to bring the delay back down */
    uint32_t too_late;         /* packets that came after their turn */
    uint32_t tx_pkts, tx_underruns, tx_send_fail;
    int      rssi_start, rssi_end;   /* dBm; 0 = unknown */
    uint32_t heap_min_free;    /* lowest free heap since boot, at the last update */
    bool     jb_on;            /* this call used the jitter buffer (the playout figures above) */
} rtp_stats_t;
void rtp_stats_get(int line, rtp_stats_t *out);

/* The jitter buffer setting (saved; on by default; applies from the next
 * call). See rtp.c. */
bool      rtp_jitter_buffer_get(void);
esp_err_t rtp_jitter_buffer_set(bool on);
/* True after a call (with it off) kept breaking up, until it's turned on or
 * the suggestion is dismissed for good. */
bool      rtp_jitter_buffer_suggested(void);
void      rtp_jitter_buffer_hint_dismiss(void);
/* A re-INVITE or UPDATE moved the far end's media: send there from now on,
 * and take media from it. No-op if unchanged. */
void rtp_set_remote(int line, const char *remote_ip, uint16_t remote_port);

/* Hold, from the SDP direction we answered with: send and receive, either,
 * or neither. rtp_start() turns both on; set it after. */
void rtp_set_direction(int line, bool send, bool recv);

/* While the direction says not to send: send silent packets anyway (early
 * media, so a server behind NAT can find us). Cleared by rtp_start(). */
void rtp_set_quiet(int line, bool on);

/* Tear down the session on `line` (call ended). Safe if not running. */
void rtp_stop(int line);

/* The telephone-event payload type the far end's SDP offered (sdp_event_pt()),
 * or -1 for none. Set before rtp_start(); it stays until set again. With -1,
 * rtp_send_event() digits go in-band as a DTMF burst in the audio instead. */
void rtp_set_event_pt(int line, int pt);

/* Queues one RFC 4733 event (0-15; digits are 0-9, 10 = *, 11 = #) for the
 * tx task, which sends it as five 20 ms event packets (100 ms), three end
 * packets, then 60 ms of audio before the next one. Up to 16 wait their turn.
 * ESP_ERR_INVALID_STATE with no session up, ESP_ERR_NO_MEM when full. */
esp_err_t rtp_send_event(int line, uint8_t event);


#ifdef __cplusplus
}
#endif
