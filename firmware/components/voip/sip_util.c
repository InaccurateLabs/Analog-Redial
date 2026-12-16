/*
 * sip_util.c — SIP header parsing. Plain C on purpose: see sip_util.h.
 */
#include "sip_util.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <ctype.h>

/* Copies a value into out; false if it didn't fit. */
static bool put(char *out, size_t outsz, const char *v, size_t n)
{
    if (n >= outsz) return false;
    memcpy(out, v, n);
    out[n] = '\0';
    return true;
}

sip_chal_err_t sip_challenge_parse(const char *h, sip_challenge_t *c, char *alg, size_t algsz)
{
    memset(c, 0, sizeof(*c));
    if (alg && algsz) alg[0] = '\0';
    while (*h == ' ' || *h == '\t') h++;
    if (strncasecmp(h, "Digest", 6) != 0 || (h[6] != ' ' && h[6] != '\t')) return SIP_CHAL_NOT_DIGEST;
    const char *p = h + 6;
    bool too_long = false, qop_seen = false;
    char algbuf[24] = "";
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        const char *name = p;
        while (*p && *p != '=' && *p != ',' && *p != ' ') p++;
        size_t nlen = (size_t)(p - name);
        while (*p == ' ') p++;
        if (*p != '=') { if (*p) p++; continue; }
        p++;
        while (*p == ' ') p++;
        /* The value: quoted (backslash escapes kept out) or a token. */
        char val[256];
        size_t vl = 0;
        bool over = false;
        if (*p == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p++;
                if (vl < sizeof(val) - 1) val[vl++] = *p; else over = true;
                p++;
            }
            if (*p == '"') p++;
        } else {
            while (*p && *p != ',' && *p != ' ' && *p != '\r' && *p != '\n') {
                if (vl < sizeof(val) - 1) val[vl++] = *p; else over = true;
                p++;
            }
        }
        val[vl] = '\0';
#define IS(k) (nlen == sizeof(k) - 1 && strncasecmp(name, k, nlen) == 0)
        if (IS("realm"))       { if (over || !put(c->realm, sizeof(c->realm), val, vl)) too_long = true; }
        else if (IS("nonce"))  { if (over || !put(c->nonce, sizeof(c->nonce), val, vl)) too_long = true; }
        else if (IS("opaque")) { if (over || !put(c->opaque, sizeof(c->opaque), val, vl)) too_long = true; }
        else if (IS("stale"))  c->stale = strcasecmp(val, "true") == 0;
        else if (IS("algorithm")) put(algbuf, sizeof(algbuf), val, vl < sizeof(algbuf) ? vl : sizeof(algbuf) - 1);
        else if (IS("qop")) {
            qop_seen = true;
            /* A list: "auth,auth-int". */
            for (char *t = val; *t; ) {
                while (*t == ' ' || *t == ',') t++;
                char *e = t;
                while (*e && *e != ',' && *e != ' ') e++;
                if (e - t == 4 && strncasecmp(t, "auth", 4) == 0) c->qop_auth = true;
                t = e;
            }
        }
#undef IS
    }
    if (alg && algsz) put(alg, algsz, algbuf, strlen(algbuf) < algsz ? strlen(algbuf) : algsz - 1);
    if (!c->nonce[0] && !too_long) return SIP_CHAL_NOT_DIGEST;
    if (algbuf[0] && strcasecmp(algbuf, "MD5") != 0) {
        if (strcasecmp(algbuf, "MD5-sess") == 0) c->sess = true;
        else return SIP_CHAL_ALGORITHM;
    }
    if (qop_seen && !c->qop_auth) return SIP_CHAL_QOP;
    if (too_long) return SIP_CHAL_TOO_LONG;
    return SIP_CHAL_OK;
}

/* ";expires=N" in one Contact entry, after its URI; -1 if none. */
static int contact_expires(const char *s, const char *e)
{
    const char *gt = memchr(s, '>', (size_t)(e - s));
    const char *p = gt ? gt : s;
    for (; p + 9 <= e; p++) {
        if (*p == ';' && strncasecmp(p + 1, "expires=", 8) == 0) {
            p += 9;
            while (p < e && *p == ' ') p++;
            if (p < e && isdigit((unsigned char)*p)) return atoi(p);
            return -1;
        }
    }
    return -1;
}

int sip_granted_expires(const char *msg, const char *ours, int requested)
{
    int mine = -1, first = -1, header = -1;
    size_t olen = ours ? strlen(ours) : 0;
    const char *p = strstr(msg, "\r\n");    /* past the status line */
    if (!p) return requested;
    p += 2;
    while (*p && !(p[0] == '\r' && p[1] == '\n')) {
        const char *eol = strstr(p, "\r\n");
        if (!eol) break;
        const char *v = NULL;
        if (strncasecmp(p, "Contact:", 8) == 0) v = p + 8;
        else if (strncasecmp(p, "m:", 2) == 0) v = p + 2;
        if (v) {
            /* One header can list several contacts, comma-separated (not
             * inside <>). */
            const char *s = v;
            bool in_uri = false;
            for (const char *q = v; q <= eol; q++) {
                if (q < eol && *q == '<') in_uri = true;
                else if (q < eol && *q == '>') in_uri = false;
                if (q == eol || (*q == ',' && !in_uri)) {
                    int x = contact_expires(s, q);
                    if (x >= 0) {
                        if (first < 0) first = x;
                        if (mine < 0 && olen) {
                            for (const char *r = s; r + olen <= q; r++)
                                if (strncasecmp(r, ours, olen) == 0) { mine = x; break; }
                        }
                    }
                    s = q + 1;
                }
            }
        } else if (strncasecmp(p, "Expires:", 8) == 0) {
            const char *q = p + 8;
            while (*q == ' ') q++;
            if (isdigit((unsigned char)*q)) header = atoi(q);
        }
        p = eol + 2;
    }
    if (mine >= 0) return mine;
    if (first >= 0) return first;
    if (header >= 0) return header;
    return requested;
}
