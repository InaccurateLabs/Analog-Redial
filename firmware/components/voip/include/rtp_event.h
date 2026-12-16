/*
 * rtp_event.h — RFC 4733 telephone-event helpers with no ESP-IDF dependency,
 * so the host tests (firmware/test/host/test_rtp_event.c) can check them
 * byte for byte. rtp.c sends the packets; voip.c reads the payload type.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 12-byte RTP header + 4-byte event payload. */
#define RTP_EVENT_PKT_LEN  16
/* -10 dBm0, the level RFC 4733 suggests for DTMF. */
#define RTP_EVENT_VOLUME   10

/* RFC 4733 event code for a key: '0'-'9' -> 0-9, '*' -> 10, '#' -> 11.
 * -1 for anything else. */
int rtp_event_code(char key);

/* The key for an event code (the reverse of rtp_event_code()), '\0' if none. */
char rtp_event_key(int code);

/* Builds one telephone-event packet into buf (RTP_EVENT_PKT_LEN bytes) and
 * returns its length. duration is in 8 kHz timestamp units. */
size_t rtp_build_event(uint8_t *buf, uint16_t seq, uint32_t ts, uint32_t ssrc,
                       uint8_t pt, bool marker, uint8_t event, bool end,
                       uint8_t volume, uint16_t duration);

/* The payload type an SDP body maps to telephone-event/8000
 * ("a=rtpmap:<pt> telephone-event/8000"), or -1 if none is offered. Accepts
 * a whole SIP message (only the part after the blank line is searched) or a
 * bare SDP body. */
int sdp_event_pt(const char *msg);

/* The SDP's first audio stream is open (port not 0), plain RTP/AVP, and lists
 * PCMU (payload 0): the only audio the board sends. Same input as
 * sdp_event_pt(). */
bool sdp_offers_pcmu(const char *msg);

#ifdef __cplusplus
}
#endif
