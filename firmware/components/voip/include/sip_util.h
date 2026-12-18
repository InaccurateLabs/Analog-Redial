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

/* Every header line called name (or its compact form cname), in order and
 * as written apart from the name, as "Name: value\r\n" lines. Returns the
 * length, 0 if there are none or they didn't fit. */
size_t sip_copy_headers(const char *msg, const char *name, const char *cname, char *out, size_t outsz);

/* The request's Via lines for a response (RFC 3261 8.2.6.2), the top one
 * stamped with where it really came from: received=src_ip, and rport=
 * src_port if it asked for rport (RFC 3581). Returns the length, 0 if none
 * or they didn't fit. */
size_t sip_response_vias(const char *msg, const char *src_ip, unsigned src_port, char *out, size_t outsz);

/* A dialog's route set from a message's Record-Route headers, as one
 * comma-separated list ("<sip:a;lr>, <sip:b;lr>"). reverse: we sent the
 * INVITE (the 2xx lists them from us outward); else we received it.
 * "" if none. False if it didn't fit. */
bool sip_route_set(const char *msg, bool reverse, char *out, size_t outsz);

/* An in-dialog request's Request-URI and Route header (RFC 3261 12.2.1.1).
 * With no route set, the target; with a loose-routing first hop (;lr), the
 * target and the whole set; with a strict router, that router's URI, and the
 * rest of the set with the target last. route_hdr is "Route: ...\r\n" or "". */
void sip_route_request(const char *route_set, const char *target, char *ruri, size_t rurisz,
                       char *route_hdr, size_t hdrsz);

/* The Q.850 cause in a message's Reason headers (RFC 3326), e.g. 21 from
 * "Reason: Q.850;cause=21;text=\"Call Rejected\"". 0 if there is none.
 * Servers that map a cause to an odd SIP code (Asterisk sends a rejected
 * call as 403) still say what happened here. */
int sip_q850_cause(const char *msg);

#ifdef __cplusplus
}
#endif
