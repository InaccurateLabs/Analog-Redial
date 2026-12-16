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

static void test_direction(void)
{
    CHECK(sdp_direction("x\r\n\r\nv=0\r\nm=audio 4000 RTP/AVP 0\r\n") == SDP_SENDRECV, "default");
    CHECK(sdp_direction("v=0\r\nm=audio 4000 RTP/AVP 0\r\na=sendonly\r\n") == SDP_SENDONLY, "media sendonly");
    CHECK(sdp_direction("v=0\r\na=inactive\r\nm=audio 4000 RTP/AVP 0\r\n") == SDP_INACTIVE, "session level");
    CHECK(sdp_direction("v=0\r\na=sendonly\r\nm=audio 4000 RTP/AVP 0\r\na=sendrecv\r\n") == SDP_SENDRECV,
          "media overrides session");
    CHECK(sdp_direction("v=0\r\nm=audio 4000 RTP/AVP 0\r\nm=video 5000 RTP/AVP 31\r\na=inactive\r\n")
          == SDP_SENDRECV, "video's attribute ignored");
    CHECK(sdp_direction("v=0\r\nc=IN IP4 0.0.0.0\r\nm=audio 4000 RTP/AVP 0\r\n") == SDP_SENDONLY,
          "0.0.0.0 hold");
    CHECK(sdp_direction("v=0\r\nc=IN IP4 0.0.0.0\r\nm=audio 4000 RTP/AVP 0\r\na=recvonly\r\n")
          == SDP_INACTIVE, "0.0.0.0 and recvonly");
    CHECK(sdp_direction("v=0\r\na=sendonlyx\r\nm=audio 4000 RTP/AVP 0\r\n") == SDP_SENDRECV, "whole word");
    CHECK(sdp_answer_direction(SDP_SENDONLY) == SDP_RECVONLY && sdp_answer_direction(SDP_RECVONLY) == SDP_SENDONLY &&
          sdp_answer_direction(SDP_INACTIVE) == SDP_INACTIVE && sdp_answer_direction(SDP_SENDRECV) == SDP_SENDRECV,
          "answer directions");
}

static void test_build(void)
{
    char b[400];
    int n = sdp_build(b, sizeof(b), 7, 2, "10.0.0.5", 4000, 96, SDP_RECVONLY);
    CHECK(n > 0 && (size_t)n == strlen(b), "length");
    CHECK(strstr(b, "o=- 7 2 IN IP4 10.0.0.5\r\n") != NULL, "origin");
    CHECK(strstr(b, "m=audio 4000 RTP/AVP 0 96\r\n") && strstr(b, "a=rtpmap:96 telephone-event/8000\r\n") &&
          strstr(b, "a=fmtp:96 0-16\r\n"), "event PT 96");
    CHECK(strstr(b, "a=recvonly\r\n") != NULL, "direction");
    CHECK(sdp_event_pt(b) == 96 && sdp_offers_pcmu(b) && sdp_direction(b) == SDP_RECVONLY, "reads back");
    sdp_build(b, sizeof(b), 7, 2, "10.0.0.5", 4000, -1, SDP_SENDRECV);
    CHECK(strstr(b, "m=audio 4000 RTP/AVP 0\r\n") && !strstr(b, "telephone-event"), "no event PT");
    CHECK(sdp_build(b, 40, 7, 2, "10.0.0.5", 4000, 101, SDP_SENDRECV) == 0, "too small");
}

static void test_parse(void)
{
    rtp_hdr_t h;
    uint8_t p[64] = { 0x80, 0x80 | 0, 0x12, 0x34, 0, 0, 0x01, 0x00, 0xAA, 0xBB, 0xCC, 0xDD };
    CHECK(rtp_parse(p, 12 + 20, &h) && h.payload == 12 && h.payload_len == 20 && h.pt == 0 && h.marker &&
          h.seq == 0x1234 && h.ts == 256 && h.ssrc == 0xAABBCCDD, "plain");
    p[0] = 0x82;   /* two CSRCs */
    CHECK(rtp_parse(p, 12 + 8 + 10, &h) && h.payload == 20 && h.payload_len == 10, "CSRCs");
    CHECK(!rtp_parse(p, 16, &h), "CSRCs past the end");
    p[0] = 0x90;   /* extension of 2 words */
    p[12] = 0xBE; p[13] = 0xDE; p[14] = 0; p[15] = 2;
    CHECK(rtp_parse(p, 12 + 4 + 8 + 5, &h) && h.payload == 24 && h.payload_len == 5, "extension");
    CHECK(!rtp_parse(p, 20, &h), "extension past the end");
    p[0] = 0xA0;   /* padding: last byte says 3 */
    p[12 + 9] = 3;
    CHECK(rtp_parse(p, 12 + 10, &h) && h.payload_len == 7, "padding");
    p[12 + 9] = 0;
    CHECK(!rtp_parse(p, 12 + 10, &h), "zero padding");
    p[12 + 9] = 11;
    CHECK(!rtp_parse(p, 12 + 10, &h), "padding longer than payload");
    p[0] = 0x40;
    CHECK(!rtp_parse(p, 30, &h), "version 1");
    CHECK(!rtp_parse(p, 11, &h), "runt");
}

static void test_seq(void)
{
    rtp_seq_state_t s = {0};
    uint32_t lost;
    CHECK(rtp_seq_check(&s, 1, 100, &lost) == RTP_SEQ_FIRST, "first");
    CHECK(rtp_seq_check(&s, 1, 101, &lost) == RTP_SEQ_OK && lost == 0, "next");
    CHECK(rtp_seq_check(&s, 1, 104, &lost) == RTP_SEQ_OK && lost == 2, "gap of two");
    CHECK(rtp_seq_check(&s, 1, 103, &lost) == RTP_SEQ_LATE, "late");
    CHECK(rtp_seq_check(&s, 1, 104, &lost) == RTP_SEQ_LATE, "duplicate");
    CHECK(rtp_seq_check(&s, 1, 105, &lost) == RTP_SEQ_OK, "resumes");
    s.expect = 65535;
    CHECK(rtp_seq_check(&s, 1, 65535, &lost) == RTP_SEQ_OK && rtp_seq_check(&s, 1, 0, &lost) == RTP_SEQ_OK,
          "wraps");
    CHECK(rtp_seq_check(&s, 1, 20000, &lost) == RTP_SEQ_RESYNC, "jump");
    CHECK(rtp_seq_check(&s, 1, 20001, &lost) == RTP_SEQ_OK && lost == 0, "follows the jump");
    CHECK(rtp_seq_check(&s, 2, 5, &lost) == RTP_SEQ_NEW_SOURCE, "new SSRC");
    CHECK(rtp_seq_check(&s, 2, 6, &lost) == RTP_SEQ_OK, "tracks the new SSRC");
}

static void test_rtcp(void)
{
    /* Report block maths: 100..109 with 103 and 104 lost. */
    rtp_seq_state_t s = {0};
    uint32_t lost;
    for (uint16_t q = 100; q < 110; q++) if (q != 103 && q != 104) rtp_seq_check(&s, 7, q, &lost);
    rtcp_rb_t rb;
    CHECK(rtcp_rb_from_seq(&s, 40, 0x11112222, 655, &rb), "block");
    CHECK(rb.ssrc == 7 && rb.ext_max == 109 && rb.lost == 2 && rb.fraction == (2 * 256) / 10 &&
          rb.jitter == 40 && rb.lsr == 0x11112222 && rb.dlsr == 655, "fields: lost %d fraction %u max %u",
          (int)rb.lost, rb.fraction, (unsigned)rb.ext_max);
    rtp_seq_check(&s, 7, 110, &lost);
    CHECK(rtcp_rb_from_seq(&s, 0, 0, 0, &rb) && rb.fraction == 0 && rb.lost == 2, "nothing lost since");
    /* A wrap counts a cycle. */
    rtp_seq_state_t w = {0};
    rtp_seq_check(&w, 1, 65534, &lost);
    rtp_seq_check(&w, 1, 65535, &lost);
    rtp_seq_check(&w, 1, 0, &lost);
    rtp_seq_check(&w, 1, 1, &lost);
    CHECK(rtcp_rb_from_seq(&w, 0, 0, 0, &rb) && rb.ext_max == 65537 && rb.lost == 0, "wrap: %u", (unsigned)rb.ext_max);
    rtp_seq_state_t none = {0};
    CHECK(!rtcp_rb_from_seq(&none, 0, 0, 0, &rb), "nothing received");

    /* Build an SR with a block, parse it back as the far end would. */
    uint8_t b[128];
    rtcp_rb_t mine = { .ssrc = 0xABCD, .fraction = 25, .lost = -3, .ext_max = 70000, .jitter = 12,
                       .lsr = 0x01020304, .dlsr = 9 };
    size_t n = rtcp_build(b, sizeof(b), 0x1234, true, 3900000000u, 0x80000000u, 160, 50, 8000, &mine, "rp-1234", false);
    CHECK(n == 52 + 20 && n % 4 == 0, "SR+block+SDES length %zu", n);
    CHECK(b[0] == 0x81 && b[1] == 200 && b[2] == 0 && b[3] == 12, "SR header");
    rtcp_info_t in;
    CHECK(rtcp_parse(b, n, 0xABCD, &in) && in.sr && in.sr_ssrc == 0x1234 &&
          in.sr_ntp_mid == ((3900000000u << 16) | 0x8000u), "SR read back");
    CHECK(in.rb && in.about_us.fraction == 25 && in.about_us.lost == -3 && in.about_us.ext_max == 70000 &&
          in.about_us.jitter == 12 && in.about_us.lsr == 0x01020304 && in.about_us.dlsr == 9 && !in.bye,
          "block read back");
    CHECK(rtcp_parse(b, n, 0x9999, &in) && !in.rb, "block about someone else");

    n = rtcp_build(b, sizeof(b), 0x1234, false, 0, 0, 0, 0, 0, NULL, "x", true);
    CHECK(n == 8 + 12 + 8 && b[1] == 201 && b[0] == 0x80, "RR, no block, BYE: %zu", n);
    CHECK(rtcp_parse(b, n, 0x1, &in) && !in.sr && !in.rb && in.bye, "BYE read back");
    CHECK(!rtcp_parse(b, n - 4, 0x1, &in), "short");
    b[1] = 202;
    CHECK(!rtcp_parse(b, n, 0x1, &in), "must start with SR or RR");
    CHECK(rtcp_build(b, 20, 1, true, 0, 0, 0, 0, 0, NULL, "x", false) == 0, "too small");
}

int main(void)
{
    test_packets();
    test_codes();
    test_sdp();
    test_pcmu();
    test_direction();
    test_build();
    test_parse();
    test_seq();
    test_rtcp();
    printf("test_rtp_event: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
