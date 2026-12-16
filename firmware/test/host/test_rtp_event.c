/* Host test for components/voip/rtp_event.c: RFC 4733 telephone-event packets
 * byte for byte (first, middle and end packets for 5, * and #), the key <->
 * event code mapping, and reading the telephone-event payload type out of an
 * SDP answer. */
#include "rtp_event.h"
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static void check_bytes(const char *what, const uint8_t *got, const uint8_t *want, size_t n)
{
    if (memcmp(got, want, n) == 0) return;
    fails++;
    printf("FAIL: %s\n  got: ", what);
    for (size_t i = 0; i < n; i++) printf("%02x ", got[i]);
    printf("\n want: ");
    for (size_t i = 0; i < n; i++) printf("%02x ", want[i]);
    printf("\n");
}

static void test_packets(void)
{
    uint8_t b[RTP_EVENT_PKT_LEN];
    const uint32_t ssrc = 0x11223344, ts = 0xA0B0C0D0;

    /* Digit 5, first packet: marker set, duration 160, PT 101. */
    CHECK(rtp_build_event(b, 0x1234, ts, ssrc, 101, true, (uint8_t)rtp_event_code('5'), false,
                          RTP_EVENT_VOLUME, 160) == RTP_EVENT_PKT_LEN, "length");
    {
        const uint8_t want[] = { 0x80, 0x80 | 101, 0x12, 0x34, 0xA0, 0xB0, 0xC0, 0xD0,
                                 0x11, 0x22, 0x33, 0x44, 5, 10, 0x00, 0xA0 };
        check_bytes("5 first", b, want, sizeof(want));
    }
    /* Middle packet (third of five): no marker, same timestamp, duration 480. */
    rtp_build_event(b, 0x1236, ts, ssrc, 101, false, 5, false, RTP_EVENT_VOLUME, 480);
    {
        const uint8_t want[] = { 0x80, 101, 0x12, 0x36, 0xA0, 0xB0, 0xC0, 0xD0,
                                 0x11, 0x22, 0x33, 0x44, 5, 10, 0x01, 0xE0 };
        check_bytes("5 middle", b, want, sizeof(want));
    }
    /* End packet: E bit, duration 800. */
    rtp_build_event(b, 0x1239, ts, ssrc, 101, false, 5, true, RTP_EVENT_VOLUME, 800);
    {
        const uint8_t want[] = { 0x80, 101, 0x12, 0x39, 0xA0, 0xB0, 0xC0, 0xD0,
                                 0x11, 0x22, 0x33, 0x44, 5, 0x80 | 10, 0x03, 0x20 };
        check_bytes("5 end", b, want, sizeof(want));
    }
    /* '*' first packet with PT 96 and a sequence number that wraps next. */
    rtp_build_event(b, 0xFFFF, 0, ssrc, 96, true, (uint8_t)rtp_event_code('*'), false, RTP_EVENT_VOLUME, 160);
    {
        const uint8_t want[] = { 0x80, 0x80 | 96, 0xFF, 0xFF, 0, 0, 0, 0,
                                 0x11, 0x22, 0x33, 0x44, 10, 10, 0x00, 0xA0 };
        check_bytes("* first", b, want, sizeof(want));
    }
    /* '#' end packet. */
    rtp_build_event(b, 7, 160, ssrc, 101, false, (uint8_t)rtp_event_code('#'), true, RTP_EVENT_VOLUME, 800);
    {
        const uint8_t want[] = { 0x80, 101, 0x00, 0x07, 0, 0, 0, 160,
                                 0x11, 0x22, 0x33, 0x44, 11, 0x80 | 10, 0x03, 0x20 };
        check_bytes("# end", b, want, sizeof(want));
    }
}

static void test_codes(void)
{
    for (char c = '0'; c <= '9'; c++) {
        CHECK(rtp_event_code(c) == c - '0', "code for %c", c);
        CHECK(rtp_event_key(c - '0') == c, "key for %d", c - '0');
    }
    CHECK(rtp_event_code('*') == 10 && rtp_event_code('#') == 11, "* and #");
    CHECK(rtp_event_key(10) == '*' && rtp_event_key(11) == '#', "keys for 10 and 11");
    CHECK(rtp_event_code('A') == -1 && rtp_event_code('\0') == -1 && rtp_event_code(' ') == -1, "bad keys");
    CHECK(rtp_event_key(12) == '\0' && rtp_event_key(-1) == '\0', "bad codes");
}

static void test_sdp(void)
{
    const char *pt101 =
        "SIP/2.0 200 OK\r\nCall-ID: x\r\nContent-Type: application/sdp\r\n\r\n"
        "v=0\r\no=- 1 1 IN IP4 10.0.0.2\r\ns=Asterisk\r\nc=IN IP4 10.0.0.2\r\nt=0 0\r\n"
        "m=audio 12000 RTP/AVP 0 101\r\na=rtpmap:0 PCMU/8000\r\n"
        "a=rtpmap:101 telephone-event/8000\r\na=fmtp:101 0-16\r\na=ptime:20\r\n";
    CHECK(sdp_event_pt(pt101) == 101, "PT 101: %d", sdp_event_pt(pt101));

    const char *pt96 =
        "v=0\r\nc=IN IP4 10.0.0.2\r\nm=audio 12000 RTP/AVP 0 96\r\n"
        "a=rtpmap:0 PCMU/8000\r\na=rtpmap:96 TELEPHONE-EVENT/8000\r\n";
    CHECK(sdp_event_pt(pt96) == 96, "PT 96, bare body, case: %d", sdp_event_pt(pt96));

    const char *none =
        "SIP/2.0 200 OK\r\n\r\nv=0\r\nc=IN IP4 10.0.0.2\r\nm=audio 12000 RTP/AVP 0\r\n"
        "a=rtpmap:0 PCMU/8000\r\n";
    CHECK(sdp_event_pt(none) == -1, "none offered: %d", sdp_event_pt(none));

    const char *several =
        "SIP/2.0 200 OK\r\n\r\nv=0\r\nm=audio 12000 RTP/AVP 8 0 9 98 100\r\n"
        "a=rtpmap:8 PCMA/8000\r\na=rtpmap:0 PCMU/8000\r\na=rtpmap:9 G722/8000\r\n"
        "a=rtpmap:98 telephone-event/16000\r\na=rtpmap:100 telephone-event/8000\r\n";
    CHECK(sdp_event_pt(several) == 100, "several rtpmap lines, 16 kHz one skipped: %d", sdp_event_pt(several));

    /* The header part never counts, even if it looks like SDP. */
    const char *in_header = "SIP/2.0 200 OK\r\nX-Junk: a=rtpmap:101 telephone-event/8000\r\n\r\nv=0\r\n";
    CHECK(sdp_event_pt(in_header) == -1, "header ignored");
    CHECK(sdp_event_pt(NULL) == -1 && sdp_event_pt("") == -1, "empty");
    CHECK(sdp_event_pt("a=rtpmap:101 telephone-event/80000\r\n") == -1, "wrong rate");
}

static void test_pcmu(void)
{
    CHECK(sdp_offers_pcmu("INVITE sip:x SIP/2.0\r\n\r\nv=0\r\nm=audio 4000 RTP/AVP 0 101\r\n"), "PCMU first");
    CHECK(sdp_offers_pcmu("v=0\r\nm=audio 4000 RTP/AVP 8 9 0\r\n"), "PCMU last");
    CHECK(sdp_offers_pcmu("v=0\r\nm=audio 4000 RTP/AVP 8 0"), "PCMU at end of text");
    CHECK(sdp_offers_pcmu("v=0\r\nm=audio 4000/2 RTP/AVP 0\r\n"), "port count");
    CHECK(!sdp_offers_pcmu("v=0\r\nm=audio 4000 RTP/AVP 8 101\r\n"), "A-law only");
    CHECK(!sdp_offers_pcmu("v=0\r\nm=audio 4000 RTP/AVP 18 100\r\n"), "100 isn't 0");
    CHECK(!sdp_offers_pcmu("v=0\r\nm=audio 0 RTP/AVP 0\r\n"), "refused stream");
    CHECK(!sdp_offers_pcmu("v=0\r\nm=audio 4000 RTP/SAVP 0\r\n"), "SRTP");
    CHECK(!sdp_offers_pcmu("v=0\r\nm=video 4000 RTP/AVP 0\r\n"), "video only");
    CHECK(!sdp_offers_pcmu("INVITE sip:x SIP/2.0\r\nContent-Length: 0\r\n\r\n"), "no SDP");
    CHECK(!sdp_offers_pcmu("X: m=audio 4000 RTP/AVP 0\r\n\r\nv=0\r\n"), "header ignored");
    CHECK(!sdp_offers_pcmu(NULL), "NULL");
}

int main(void)
{
    test_packets();
    test_codes();
    test_sdp();
    test_pcmu();
    printf("test_rtp_event: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
