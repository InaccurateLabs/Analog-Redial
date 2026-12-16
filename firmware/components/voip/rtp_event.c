/*
 * rtp_event.c — RFC 4733 packet building and SDP payload-type lookup. Plain C
 * on purpose: see rtp_event.h.
 */
#include "rtp_event.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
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
