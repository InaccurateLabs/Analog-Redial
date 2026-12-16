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

/* An SDP media direction (RFC 3264 6.1). */
typedef enum { SDP_SENDRECV = 0, SDP_SENDONLY, SDP_RECVONLY, SDP_INACTIVE } sdp_dir_t;

/* The direction of the first audio stream: its own a= attribute, else the
 * session's, else sendrecv. An old-style hold (c=IN IP4 0.0.0.0) means the
 * far end receives nothing: sendrecv becomes sendonly, recvonly inactive. */
sdp_dir_t sdp_direction(const char *msg);
/* Our side of an offer's direction: sendonly <-> recvonly, the rest as is. */
sdp_dir_t sdp_answer_direction(sdp_dir_t offer);
const char *sdp_dir_name(sdp_dir_t d);

/* Our SDP: PCMU, plus telephone-event at event_pt unless it is -1 (an answer
 * to an offer without one must leave it out). Returns the length, 0 if it
 * didn't fit. */
int sdp_build(char *buf, size_t sz, uint32_t sess_id, uint32_t sess_ver, const char *ip,
              uint16_t port, int event_pt, sdp_dir_t dir);

/* One received RTP packet's header (RFC 3550 5.1). */
typedef struct {
    uint8_t  pt;
    bool     marker;
    uint16_t seq;
    uint32_t ts;
    uint32_t ssrc;
    size_t   payload;       /* offset of the payload, past CSRCs and any extension */
    size_t   payload_len;   /* without padding */
} rtp_hdr_t;

/* Parses an RTP packet: version 2, CSRCs, the X extension and P padding.
 * False if it isn't one or doesn't add up. */
bool rtp_parse(const uint8_t *buf, size_t n, rtp_hdr_t *h);

/* Receive sequence tracking for one stream. */
typedef struct {
    bool     seen;
    uint32_t ssrc;
    uint16_t expect;
} rtp_seq_state_t;

typedef enum {
    RTP_SEQ_OK,           /* in order, possibly after a gap (lost is set) */
    RTP_SEQ_FIRST,        /* the first packet */
    RTP_SEQ_NEW_SOURCE,   /* a new SSRC: tracking starts over */
    RTP_SEQ_LATE,         /* older than one already played, or a duplicate: drop it */
    RTP_SEQ_RESYNC,       /* far out of line: the sender restarted; play and follow it */
} rtp_seq_t;

#define RTP_SEQ_MAX_JUMP 3000   /* a gap up to 60 s of 20 ms packets is loss */
#define RTP_SEQ_MAX_LATE 100    /* up to 2 s behind is a late packet */

rtp_seq_t rtp_seq_check(rtp_seq_state_t *s, uint32_t ssrc, uint16_t seq, uint32_t *lost);

#ifdef __cplusplus
}
#endif
