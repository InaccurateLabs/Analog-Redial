/*
 * sip_util.h — SIP header parsing with no ESP-IDF dependencies, so
 * firmware/test/host can cover it (like rtp_event.h).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A Digest challenge (WWW-Authenticate / Proxy-Authenticate, RFC 2617 and
 * RFC 8760), the parts we answer. */
typedef struct {
    char realm[64];
    char nonce[192];
    char opaque[96];
    bool qop_auth;      /* the server offers qop=auth */
    bool sess;          /* algorithm=MD5-sess */
    bool stale;         /* stale=true: the nonce expired, the password was fine */
} sip_challenge_t;

typedef enum {
    SIP_CHAL_OK = 0,
    SIP_CHAL_NOT_DIGEST,    /* another scheme, or no nonce */
    SIP_CHAL_ALGORITHM,     /* an algorithm other than MD5 or MD5-sess */
    SIP_CHAL_QOP,           /* qop offered, but only auth-int */
    SIP_CHAL_TOO_LONG,      /* realm, nonce or opaque longer than we keep */
} sip_chal_err_t;

/* Parses a challenge header's value ("Digest realm=..., nonce=..."). The
 * algorithm name, if any, goes into alg (for logging). */
sip_chal_err_t sip_challenge_parse(const char *hdrval, sip_challenge_t *c, char *alg, size_t algsz);

/* The registration time a REGISTER's 2xx granted us, in seconds: the
 * expires parameter of the Contact containing `ours` (e.g.
 * "sip:1001@192.168.1.5:5060"), else of the only or first Contact, else the
 * Expires header, else `requested`. A whole message, headers only searched. */
int sip_granted_expires(const char *msg, const char *ours, int requested);

#ifdef __cplusplus
}
#endif
