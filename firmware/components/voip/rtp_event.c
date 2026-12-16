/*
 * rtp_event.c — RFC 4733 packet building, SDP reading and writing, and RTP
 * header parsing. Plain C on purpose: see rtp_event.h.
 */
#include "rtp_event.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>

int rtp_event_code(char key)
{
    if (key >= '0' && key <= '9') return key - '0';
    if (key == '*') return 10;
    if (key == '#') return 11;
    return -1;
}

char rtp_event_key(int code)
{
    if (code >= 0 && code <= 9) return (char)('0' + code);
    if (code == 10) return '*';
    if (code == 11) return '#';
    return '\0';
}

size_t rtp_build_event(uint8_t *buf, uint16_t seq, uint32_t ts, uint32_t ssrc,
                       uint8_t pt, bool marker, uint8_t event, bool end,
                       uint8_t volume, uint16_t duration)
{
    /* RTP header (RFC 3550): V=2, no padding/extension/CSRC. */
    buf[0] = 0x80;
    buf[1] = (uint8_t)((marker ? 0x80 : 0x00) | (pt & 0x7F));
    buf[2] = (uint8_t)(seq >> 8);
    buf[3] = (uint8_t)seq;
    buf[4] = (uint8_t)(ts >> 24);
    buf[5] = (uint8_t)(ts >> 16);
    buf[6] = (uint8_t)(ts >> 8);
    buf[7] = (uint8_t)ts;
    buf[8] = (uint8_t)(ssrc >> 24);
    buf[9] = (uint8_t)(ssrc >> 16);
    buf[10] = (uint8_t)(ssrc >> 8);
    buf[11] = (uint8_t)ssrc;
    /* Payload (RFC 4733 section 2.3): event, E|R|volume, duration. R stays 0. */
    buf[12] = event;
    buf[13] = (uint8_t)((end ? 0x80 : 0x00) | (volume & 0x3F));
    buf[14] = (uint8_t)(duration >> 8);
    buf[15] = (uint8_t)duration;
    return RTP_EVENT_PKT_LEN;
}

int sdp_event_pt(const char *msg)
{
    if (!msg) return -1;
    const char *body = strstr(msg, "\r\n\r\n");
    body = body ? body + 4 : msg;
    for (const char *p = body; *p; ) {
        if (strncasecmp(p, "a=rtpmap:", 9) == 0) {
            const char *q = p + 9;
            char *end;
            long pt = strtol(q, &end, 10);
            if (end != q && pt >= 0 && pt <= 127) {
                while (*end == ' ' || *end == '\t') end++;
                if (strncasecmp(end, "telephone-event/8000", 20) == 0) {
                    char after = end[20];
                    /* "telephone-event/8000" exactly, or followed by "/1" (channels). */
                    if (after == '\0' || after == '\r' || after == '\n' || after == '/' ||
                        after == ' ' || after == '\t')
                        return (int)pt;
                }
            }
        }
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return -1;
}

bool sdp_offers_pcmu(const char *msg)
{
    if (!msg) return false;
    const char *body = strstr(msg, "\r\n\r\n");
    body = body ? body + 4 : msg;
    for (const char *p = body; *p; ) {
        if (strncmp(p, "m=audio ", 8) == 0) {
            /* m=audio <port> RTP/AVP <fmt> <fmt> ... -- port 0 is a refused stream. */
            char *end;
            long port = strtol(p + 8, &end, 10);
            if (end == p + 8 || port <= 0) return false;
            if (*end == '/') strtol(end + 1, &end, 10);   /* <port>/<count> */
            while (*end == ' ') end++;
            if (strncmp(end, "RTP/AVP ", 8) != 0) return false;
            const char *q = end + 8;
            while (*q && *q != '\r' && *q != '\n') {
                while (*q == ' ') q++;
                if (q[0] == '0' && (q[1] == ' ' || q[1] == '\r' || q[1] == '\n' || q[1] == '\0'))
                    return true;
                while (*q && *q != ' ' && *q != '\r' && *q != '\n') q++;
            }
            return false;   /* only the first audio stream counts */
        }
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

/* The SDP body after the blank line, or the whole text if there is none. */
static const char *sdp_body(const char *msg)
{
    const char *body = strstr(msg, "\r\n\r\n");
    return body ? body + 4 : msg;
}

/* The direction attribute on one line ("a=sendonly"...), or -1. */
static int dir_attr(const char *p)
{
    if (strncmp(p, "a=", 2) != 0) return -1;
    static const struct { const char *s; sdp_dir_t d; } k[] = {
        { "sendrecv", SDP_SENDRECV }, { "sendonly", SDP_SENDONLY },
        { "recvonly", SDP_RECVONLY }, { "inactive", SDP_INACTIVE },
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        size_t n = strlen(k[i].s);
        if (strncmp(p + 2, k[i].s, n) == 0 && (p[2 + n] == '\r' || p[2 + n] == '\n' || p[2 + n] == '\0'))
            return (int)k[i].d;
    }
    return -1;
}

sdp_dir_t sdp_direction(const char *msg)
{
    if (!msg) return SDP_SENDRECV;
    int session = -1, media = -1;
    bool in_audio = false, seen_m = false, hold_addr = false;
    for (const char *p = sdp_body(msg); *p; ) {
        if (p[0] == 'm' && p[1] == '=') {
            if (seen_m && in_audio) break;          /* past the first audio stream */
            in_audio = strncmp(p, "m=audio ", 8) == 0;
            seen_m = true;
        } else if (strncmp(p, "c=IN IP4 0.0.0.0", 16) == 0 &&
                   (p[16] == '\r' || p[16] == '\n' || p[16] == '\0')) {
            if (!seen_m || in_audio) hold_addr = true;   /* RFC 2543 hold */
        } else {
            int d = dir_attr(p);
            if (d >= 0) {
                if (!seen_m) session = d;
                else if (in_audio && media < 0) media = d;
            }
        }
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    sdp_dir_t d = media >= 0 ? (sdp_dir_t)media : session >= 0 ? (sdp_dir_t)session : SDP_SENDRECV;
    /* The old hold address: the far end receives nothing, whatever it says. */
    if (hold_addr) d = (d == SDP_SENDRECV || d == SDP_SENDONLY) ? SDP_SENDONLY : SDP_INACTIVE;
    return d;
}

sdp_dir_t sdp_answer_direction(sdp_dir_t offer)
{
    switch (offer) {
    case SDP_SENDONLY: return SDP_RECVONLY;
    case SDP_RECVONLY: return SDP_SENDONLY;
    case SDP_INACTIVE: return SDP_INACTIVE;
    default:           return SDP_SENDRECV;
    }
}

const char *sdp_dir_name(sdp_dir_t d)
{
    switch (d) {
    case SDP_SENDONLY: return "sendonly";
    case SDP_RECVONLY: return "recvonly";
    case SDP_INACTIVE: return "inactive";
    default:           return "sendrecv";
    }
}

int sdp_build(char *buf, size_t sz, uint32_t sess_id, uint32_t sess_ver, const char *ip,
              uint16_t port, int event_pt, sdp_dir_t dir)
{
    int n;
    if (event_pt >= 0 && event_pt <= 127)
        n = snprintf(buf, sz,
            "v=0\r\no=- %lu %lu IN IP4 %s\r\ns=phone\r\nc=IN IP4 %s\r\nt=0 0\r\n"
            "m=audio %u RTP/AVP 0 %d\r\na=rtpmap:0 PCMU/8000\r\n"
            "a=rtpmap:%d telephone-event/8000\r\na=fmtp:%d 0-16\r\na=ptime:20\r\na=%s\r\n",
            (unsigned long)sess_id, (unsigned long)sess_ver, ip, ip, (unsigned)port,
            event_pt, event_pt, event_pt, sdp_dir_name(dir));
    else
        n = snprintf(buf, sz,
            "v=0\r\no=- %lu %lu IN IP4 %s\r\ns=phone\r\nc=IN IP4 %s\r\nt=0 0\r\n"
            "m=audio %u RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\na=ptime:20\r\na=%s\r\n",
            (unsigned long)sess_id, (unsigned long)sess_ver, ip, ip, (unsigned)port,
            sdp_dir_name(dir));
    return (n > 0 && (size_t)n < sz) ? n : 0;
}

bool rtp_parse(const uint8_t *buf, size_t n, rtp_hdr_t *h)
{
    if (n < 12 || (buf[0] >> 6) != 2) return false;
    size_t off = 12 + (size_t)(buf[0] & 0x0F) * 4;     /* CSRC list */
    if (off > n) return false;
    if (buf[0] & 0x10) {                                /* header extension */
        if (off + 4 > n) return false;
        off += 4 + (((size_t)buf[off + 2] << 8) | buf[off + 3]) * 4;
        if (off > n) return false;
    }
    size_t end = n;
    if (buf[0] & 0x20) {                                /* padding */
        uint8_t pad = buf[n - 1];
        if (pad == 0 || pad > end - off) return false;
        end -= pad;
    }
    h->pt = buf[1] & 0x7F;
    h->marker = (buf[1] & 0x80) != 0;
    h->seq = (uint16_t)((buf[2] << 8) | buf[3]);
    h->ts = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) | ((uint32_t)buf[6] << 8) | buf[7];
    h->ssrc = ((uint32_t)buf[8] << 24) | ((uint32_t)buf[9] << 16) | ((uint32_t)buf[10] << 8) | buf[11];
    h->payload = off;
    h->payload_len = end - off;
    return true;
}

/* A stream starting (again) at seq. */
static void seq_restart(rtp_seq_state_t *s, uint32_t ssrc, uint16_t seq)
{
    s->seen = true;
    s->ssrc = ssrc;
    s->expect = (uint16_t)(seq + 1);
    s->base = seq;
    s->cycles = 0;
    s->received = 1;
    s->expected_prior = s->received_prior = 0;
}

/* seq is in order (expect or a gap after it): move on, counting a wrap. */
static void seq_advance(rtp_seq_state_t *s, uint16_t seq)
{
    if (seq < (uint16_t)(s->expect - 1)) s->cycles += 65536;
    s->expect = (uint16_t)(seq + 1);
}

rtp_seq_t rtp_seq_check(rtp_seq_state_t *s, uint32_t ssrc, uint16_t seq, uint32_t *lost)
{
    *lost = 0;
    if (!s->seen || ssrc != s->ssrc) {
        rtp_seq_t r = s->seen ? RTP_SEQ_NEW_SOURCE : RTP_SEQ_FIRST;
        seq_restart(s, ssrc, seq);
        return r;
    }
    int16_t d = (int16_t)(seq - s->expect);
    if (d == 0) { seq_advance(s, seq); s->received++; return RTP_SEQ_OK; }
    if (d > 0 && d <= RTP_SEQ_MAX_JUMP) {
        *lost = (uint32_t)d;
        seq_advance(s, seq);
        s->received++;
        return RTP_SEQ_OK;
    }
    if (d < 0 && d >= -RTP_SEQ_MAX_LATE) { s->received++; return RTP_SEQ_LATE; }
    /* Far out of line: the sender restarted its numbering. Follow it. */
    seq_restart(s, ssrc, seq);
    return RTP_SEQ_RESYNC;
}

bool rtcp_rb_from_seq(rtp_seq_state_t *s, uint32_t jitter_ts, uint32_t lsr, uint32_t dlsr, rtcp_rb_t *rb)
{
    if (!s->seen) return false;
    uint32_t ext_max = s->cycles + (uint16_t)(s->expect - 1);
    uint32_t expected = ext_max - s->base + 1;
    int64_t lost = (int64_t)expected - (int64_t)s->received;
    if (lost > 0x7FFFFF) lost = 0x7FFFFF;
    if (lost < -0x800000) lost = -0x800000;
    uint32_t exp_int = expected - s->expected_prior;
    uint32_t rec_int = s->received - s->received_prior;
    s->expected_prior = expected;
    s->received_prior = s->received;
    int64_t lost_int = (int64_t)exp_int - (int64_t)rec_int;
    rb->ssrc = s->ssrc;
    rb->fraction = (exp_int == 0 || lost_int <= 0) ? 0 : (uint8_t)((lost_int << 8) / exp_int);
    rb->lost = (int32_t)lost;
    rb->ext_max = ext_max;
    rb->jitter = jitter_ts;
    rb->lsr = lsr;
    rb->dlsr = dlsr;
    return true;
}

static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

size_t rtcp_build(uint8_t *buf, size_t sz, uint32_t ssrc, bool sender, uint32_t ntp_sec,
                  uint32_t ntp_frac, uint32_t rtp_ts, uint32_t pkts, uint32_t octets,
                  const rtcp_rb_t *rb, const char *cname, bool bye)
{
    size_t cl = cname ? strlen(cname) : 0;
    if (cl > 255) cl = 255;
    size_t rep = (sender ? 28 : 8) + (rb ? 24 : 0);
    size_t sdes = (8 + 2 + cl + 1 + 3) & ~(size_t)3;   /* items end with a null, padded to 32 bits */
    size_t total = rep + sdes + (bye ? 8 : 0);
    if (total > sz) return 0;
    memset(buf, 0, total);
    uint8_t *p = buf;
    p[0] = 0x80 | (rb ? 1 : 0);
    p[1] = sender ? 200 : 201;
    p[2] = (uint8_t)((rep / 4 - 1) >> 8); p[3] = (uint8_t)(rep / 4 - 1);
    put32(p + 4, ssrc);
    uint8_t *q = p + 8;
    if (sender) {
        put32(q, ntp_sec); put32(q + 4, ntp_frac); put32(q + 8, rtp_ts);
        put32(q + 12, pkts); put32(q + 16, octets);
        q += 20;
    }
    if (rb) {
        put32(q, rb->ssrc);
        q[4] = rb->fraction;
        uint32_t l = (uint32_t)rb->lost & 0xFFFFFF;
        q[5] = l >> 16; q[6] = l >> 8; q[7] = l;
        put32(q + 8, rb->ext_max); put32(q + 12, rb->jitter);
        put32(q + 16, rb->lsr); put32(q + 20, rb->dlsr);
    }
    p = buf + rep;
    p[0] = 0x81;
    p[1] = 202;
    p[2] = (uint8_t)((sdes / 4 - 1) >> 8); p[3] = (uint8_t)(sdes / 4 - 1);
    put32(p + 4, ssrc);
    p[8] = 1;                       /* CNAME */
    p[9] = (uint8_t)cl;
    memcpy(p + 10, cname, cl);
    if (bye) {
        p = buf + rep + sdes;
        p[0] = 0x81;
        p[1] = 203;
        p[3] = 1;
        put32(p + 4, ssrc);
    }
    return total;
}

bool rtcp_parse(const uint8_t *buf, size_t n, uint32_t our_ssrc, rtcp_info_t *out)
{
    memset(out, 0, sizeof(*out));
    if (n < 8 || (buf[0] >> 6) != 2 || (buf[1] != 200 && buf[1] != 201)) return false;
    size_t off = 0;
    while (off + 4 <= n) {
        const uint8_t *p = buf + off;
        if ((p[0] >> 6) != 2) return false;
        size_t len = ((size_t)((p[2] << 8) | p[3]) + 1) * 4;
        if (off + len > n) return false;
        uint8_t pt = p[1], rc = p[0] & 0x1F;
        if ((pt == 200 || pt == 201) && len >= 8) {
            size_t blocks = 8;
            if (pt == 200) {
                if (len < 28) return false;
                out->sr = true;
                out->sr_ssrc = get32(p + 4);
                out->sr_ntp_mid = (get32(p + 8) << 16) | (get32(p + 12) >> 16);
                blocks = 28;
            }
            for (uint8_t i = 0; i < rc && blocks + 24 <= len; i++, blocks += 24) {
                const uint8_t *b = p + blocks;
                if (get32(b) != our_ssrc) continue;
                out->rb = true;
                out->about_us.ssrc = our_ssrc;
                out->about_us.fraction = b[4];
                int32_t l = ((int32_t)b[5] << 16) | (b[6] << 8) | b[7];
                if (l & 0x800000) l -= 0x1000000;
                out->about_us.lost = l;
                out->about_us.ext_max = get32(b + 8);
                out->about_us.jitter = get32(b + 12);
                out->about_us.lsr = get32(b + 16);
                out->about_us.dlsr = get32(b + 20);
            }
        } else if (pt == 203) {
            out->bye = true;
        }
        off += len;
    }
    return off == n;
}
