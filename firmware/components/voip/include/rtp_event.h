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
    /* For RTCP reports (RFC 3550 A.3): the first sequence number, wraps
     * counted, packets received, and both at the last report. */
    uint32_t base;
    uint32_t cycles;
    uint32_t received;
    uint32_t expected_prior, received_prior;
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

/* ---- RTCP (RFC 3550 6) ---- */

/* One report block: what one side receives from the other. */
typedef struct {
    uint32_t ssrc;          /* the source it reports on */
    uint8_t  fraction;      /* lost since the last report, /256 */
    int32_t  lost;          /* cumulative, 24 bits signed */
    uint32_t ext_max;       /* highest sequence number, with wraps */
    uint32_t jitter;        /* in timestamp units (1/8000 s) */
    uint32_t lsr;           /* the last SR's NTP time, middle 32 bits; 0 = none */
    uint32_t dlsr;          /* delay since it, 1/65536 s */
} rtcp_rb_t;

/* A report block on the stream s tracks, updating its "since the last
 * report" counters. jitter_ts is the jitter in timestamp units. False if
 * nothing has been received. */
bool rtcp_rb_from_seq(rtp_seq_state_t *s, uint32_t jitter_ts, uint32_t lsr, uint32_t dlsr, rtcp_rb_t *rb);

/* Builds a compound RTCP packet: an SR (sender: we sent media since the
 * last report) or an RR, with rb if given, then SDES CNAME, then BYE if
 * bye. Returns its length, 0 if it doesn't fit. */
size_t rtcp_build(uint8_t *buf, size_t sz, uint32_t ssrc, bool sender, uint32_t ntp_sec,
                  uint32_t ntp_frac, uint32_t rtp_ts, uint32_t pkts, uint32_t octets,
                  const rtcp_rb_t *rb, const char *cname, bool bye);

/* What a received compound RTCP packet says. */
typedef struct {
    bool     sr;            /* it has a sender report */
    uint32_t sr_ssrc;
    uint32_t sr_ntp_mid;    /* its NTP time, middle 32 bits (our next LSR) */
    bool     rb;            /* it has a report block about our_ssrc */
    rtcp_rb_t about_us;
    bool     bye;
} rtcp_info_t;

/* Parses one: false if it isn't valid RTCP (version, lengths, first packet
 * SR or RR). */
bool rtcp_parse(const uint8_t *buf, size_t n, uint32_t our_ssrc, rtcp_info_t *out);

#ifdef __cplusplus
}
#endif
