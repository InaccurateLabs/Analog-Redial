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

int main(void)
{
    test_challenge();
    test_expires();
    printf("test_sip_util: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
