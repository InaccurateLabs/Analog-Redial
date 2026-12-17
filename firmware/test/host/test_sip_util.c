/* Host tests for sip_util.c: Digest challenges and granted registration time. */
#include "sip_util.h"
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                              printf(__VA_ARGS__); printf("\n"); } } while (0)

static void test_challenge(void)
{
    sip_challenge_t c;
    char alg[24];
    CHECK(sip_challenge_parse("Digest realm=\"asterisk\",nonce=\"1700000000/abc\",opaque=\"5d2a\","
                              "algorithm=MD5,qop=\"auth\"", &c, alg, sizeof(alg)) == SIP_CHAL_OK,
          "Asterisk challenge");
    CHECK(!strcmp(c.realm, "asterisk") && !strcmp(c.nonce, "1700000000/abc") && !strcmp(c.opaque, "5d2a") &&
          c.qop_auth && !c.sess && !c.stale && !strcmp(alg, "MD5"), "fields");

    CHECK(sip_challenge_parse("Digest nonce=\"n\", realm=\"r\", stale=TRUE", &c, NULL, 0) == SIP_CHAL_OK &&
          c.stale && !c.qop_auth && !c.opaque[0], "stale, no qop, no algorithm");
    CHECK(sip_challenge_parse("Digest realm=\"r\", nonce=\"n\", algorithm=MD5-sess, qop=\"auth,auth-int\"",
                              &c, alg, sizeof(alg)) == SIP_CHAL_OK && c.sess && c.qop_auth, "MD5-sess, qop list");
    CHECK(sip_challenge_parse("Digest realm=\"r\", nonce=\"n\", algorithm=SHA-256", &c, alg, sizeof(alg)) ==
          SIP_CHAL_ALGORITHM && !strcmp(alg, "SHA-256"), "SHA-256 refused");
    CHECK(sip_challenge_parse("Digest realm=\"r\", nonce=\"n\", qop=\"auth-int\"", &c, NULL, 0) == SIP_CHAL_QOP,
          "auth-int only");
    CHECK(sip_challenge_parse("Basic realm=\"r\"", &c, NULL, 0) == SIP_CHAL_NOT_DIGEST, "Basic");
    CHECK(sip_challenge_parse("Digest realm=\"r\"", &c, NULL, 0) == SIP_CHAL_NOT_DIGEST, "no nonce");
    /* A realm that contains "nonce=" mustn't be read as the nonce. */
    CHECK(sip_challenge_parse("Digest realm=\"x, nonce=bad\", nonce=\"good\"", &c, NULL, 0) == SIP_CHAL_OK &&
          !strcmp(c.nonce, "good") && !strcmp(c.realm, "x, nonce=bad"), "quoted comma");
    CHECK(sip_challenge_parse("Digest realm=\"a\\\"b\", nonce=\"n\"", &c, NULL, 0) == SIP_CHAL_OK &&
          !strcmp(c.realm, "a\"b"), "escaped quote");

    char big[400];
    int n = snprintf(big, sizeof(big), "Digest realm=\"r\", nonce=\"");
    memset(big + n, 'a', 200);
    strcpy(big + n + 200, "\"");
    CHECK(sip_challenge_parse(big, &c, NULL, 0) == SIP_CHAL_TOO_LONG, "200-char nonce");
    memset(big + n, 'a', 191);
    strcpy(big + n + 191, "\"");
    CHECK(sip_challenge_parse(big, &c, NULL, 0) == SIP_CHAL_OK && strlen(c.nonce) == 191, "191-char nonce fits");
}

static void test_expires(void)
{
    const char *ours = "sip:1001@10.0.0.5:5060";
    CHECK(sip_granted_expires("SIP/2.0 200 OK\r\nContact: <sip:1001@10.0.0.5:5060>;expires=119\r\n"
                              "Expires: 120\r\n\r\n", ours, 120) == 119, "our contact");
    CHECK(sip_granted_expires("SIP/2.0 200 OK\r\nContact: <sip:1001@10.0.0.9:5060>;expires=30, "
                              "<sip:1001@10.0.0.5:5060;ob>;expires=600\r\n\r\n", ours, 120) == 600,
          "ours among several");
    CHECK(sip_granted_expires("SIP/2.0 200 OK\r\nm: <sip:1001@10.0.0.5:5060>;Expires=45\r\n\r\n", ours, 120) == 45,
          "compact name, case");
    CHECK(sip_granted_expires("SIP/2.0 200 OK\r\nContact: <sip:1001@203.0.113.1:40000>;expires=300\r\n\r\n",
                              ours, 120) == 300, "rewritten contact: the first");
    CHECK(sip_granted_expires("SIP/2.0 200 OK\r\nExpires: 3600\r\nContact: <sip:1001@10.0.0.5:5060>\r\n\r\n",
                              ours, 120) == 3600, "Expires header");
    CHECK(sip_granted_expires("SIP/2.0 200 OK\r\nContent-Length: 0\r\n\r\n", ours, 120) == 120, "nothing: asked");
    CHECK(sip_granted_expires("SIP/2.0 200 OK\r\nContact: <sip:1001@10.0.0.5:5060;expires=9>\r\n\r\n", ours, 120)
          == 120, "URI parameter isn't the header parameter");
    CHECK(sip_granted_expires("SIP/2.0 200 OK\r\n\r\nContact: <sip:x>;expires=5\r\n", ours, 120) == 120,
          "body ignored");
}

static void test_vias(void)
{
    char out[512];
    const char *one = "INVITE sip:a SIP/2.0\r\nVia: SIP/2.0/UDP 10.0.0.1:5060;branch=z9hG4bKx;rport\r\n"
                      "From: x\r\n\r\n";
    CHECK(sip_response_vias(one, "10.0.0.1", 5060, out, sizeof(out)) &&
          !strcmp(out, "Via: SIP/2.0/UDP 10.0.0.1:5060;branch=z9hG4bKx;rport=5060;received=10.0.0.1\r\n"),
          "rport filled, received added: %s", out);
    const char *nat = "INVITE sip:a SIP/2.0\r\nVia: SIP/2.0/UDP 192.168.1.9:5060;branch=z9hG4bKy\r\n\r\n";
    CHECK(sip_response_vias(nat, "203.0.113.4", 40000, out, sizeof(out)) &&
          !strcmp(out, "Via: SIP/2.0/UDP 192.168.1.9:5060;branch=z9hG4bKy;received=203.0.113.4\r\n"),
          "other host: received: %s", out);
    const char *same = "INVITE sip:a SIP/2.0\r\nv: SIP/2.0/UDP 10.0.0.1;branch=z9hG4bKz\r\n\r\n";
    CHECK(sip_response_vias(same, "10.0.0.1", 5060, out, sizeof(out)) &&
          !strcmp(out, "Via: SIP/2.0/UDP 10.0.0.1;branch=z9hG4bKz\r\n"), "same host, compact: %s", out);
    const char *many = "INVITE sip:a SIP/2.0\r\nVia: SIP/2.0/UDP p1;branch=z9hG4bK1;rport, "
                       "SIP/2.0/UDP p0;branch=z9hG4bK0\r\nMax-Forwards: 69\r\n"
                       "Via: SIP/2.0/UDP 10.0.0.7:5060;branch=z9hG4bK2\r\n\r\n";
    CHECK(sip_response_vias(many, "10.0.0.2", 5070, out, sizeof(out)) &&
          !strcmp(out, "Via: SIP/2.0/UDP p1;branch=z9hG4bK1;rport=5070;received=10.0.0.2, "
                       "SIP/2.0/UDP p0;branch=z9hG4bK0\r\nVia: SIP/2.0/UDP 10.0.0.7:5060;branch=z9hG4bK2\r\n"),
          "all Vias in order, top only stamped: %s", out);
    CHECK(sip_response_vias("INVITE sip:a SIP/2.0\r\n\r\n", "1.2.3.4", 1, out, sizeof(out)) == 0, "none");
    CHECK(sip_response_vias(one, "10.0.0.1", 5060, out, 40) == 0, "too small");
}

static void test_routes(void)
{
    char set[256], ruri[128], hdr[300];
    const char *ok2xx = "SIP/2.0 200 OK\r\nRecord-Route: <sip:p2.example;lr>\r\n"
                        "Record-Route: <sip:p1.example;lr;ftag=a,b>, <sip:p0.example;lr>\r\n\r\n"
                        "Record-Route: <sip:body>\r\n";
    CHECK(sip_route_set(ok2xx, false, set, sizeof(set)) &&
          !strcmp(set, "<sip:p2.example;lr>, <sip:p1.example;lr;ftag=a,b>, <sip:p0.example;lr>"),
          "received order, comma inside <>: %s", set);
    CHECK(sip_route_set(ok2xx, true, set, sizeof(set)) &&
          !strcmp(set, "<sip:p0.example;lr>, <sip:p1.example;lr;ftag=a,b>, <sip:p2.example;lr>"),
          "reversed for our INVITE: %s", set);
    CHECK(sip_route_set("SIP/2.0 200 OK\r\nContact: <sip:x>\r\n\r\n", true, set, sizeof(set)) && !set[0],
          "no Record-Route");
    CHECK(!sip_route_set(ok2xx, false, set, 20), "too small");

    sip_route_request("", "sip:1001@10.0.0.5:5060", ruri, sizeof(ruri), hdr, sizeof(hdr));
    CHECK(!strcmp(ruri, "sip:1001@10.0.0.5:5060") && !hdr[0], "no route set");
    sip_route_request("<sip:p0.example;lr>, <sip:p1.example;lr>", "sip:t@h", ruri, sizeof(ruri), hdr, sizeof(hdr));
    CHECK(!strcmp(ruri, "sip:t@h") && !strcmp(hdr, "Route: <sip:p0.example;lr>, <sip:p1.example;lr>\r\n"),
          "loose: %s / %s", ruri, hdr);
    sip_route_request("<sip:strict.example;maddr=1.2.3.4>, <sip:p1.example;lr>", "sip:t@h", ruri, sizeof(ruri),
                      hdr, sizeof(hdr));
    CHECK(!strcmp(ruri, "sip:strict.example;maddr=1.2.3.4") &&
          !strcmp(hdr, "Route: <sip:p1.example;lr>, <sip:t@h>\r\n"), "strict: %s / %s", ruri, hdr);
    sip_route_request("<sip:strict.example>", "sip:t@h", ruri, sizeof(ruri), hdr, sizeof(hdr));
    CHECK(!strcmp(ruri, "sip:strict.example") && !strcmp(hdr, "Route: <sip:t@h>\r\n"), "strict alone: %s", hdr);
    sip_route_request("<sip:p.example;lrx>", "sip:t@h", ruri, sizeof(ruri), hdr, sizeof(hdr));
    CHECK(!strcmp(ruri, "sip:p.example;lrx"), "lrx isn't lr");
}

static void test_q850(void)
{
    CHECK(sip_q850_cause("SIP/2.0 403 Forbidden\r\nVia: x\r\nReason: Q.850;cause=21\r\n\r\n") == 21, "asterisk decline");
    CHECK(sip_q850_cause("SIP/2.0 486 Busy\r\nreason: SIP;cause=486;text=\"Busy\", Q.850 ; Cause = 17 ;text=\"x\"\r\n\r\n") == 17,
          "second of two, spaces, case");
    CHECK(sip_q850_cause("SIP/2.0 480 X\r\nReason: SIP;cause=480\r\nReason: Q.850;text=\"a\";cause=19\r\n\r\n") == 19,
          "second header, cause after text");
    CHECK(sip_q850_cause("SIP/2.0 403 Forbidden\r\nContent-Length: 0\r\n\r\n") == 0, "none");
    CHECK(sip_q850_cause("SIP/2.0 403 Forbidden\r\nReason: SIP;cause=403\r\n\r\n") == 0, "SIP cause only");
    CHECK(sip_q850_cause("SIP/2.0 403 F\r\n\r\nReason: Q.850;cause=21\r\n") == 0, "body ignored");
}

int main(void)
{
    test_challenge();
    test_expires();
    test_vias();
    test_routes();
    test_q850();
    printf("test_sip_util: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
