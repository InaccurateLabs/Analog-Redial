/*
 * sip_util.c — SIP header parsing. Plain C on purpose: see sip_util.h.
 */
#include "sip_util.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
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

/* The end of a header line's name: msg points at a line; true if it is
 * name or cname, with *val set past the colon and spaces. */
static bool header_is(const char *p, const char *name, const char *cname, const char **val)
{
    size_t nl = strlen(name), cl = cname ? strlen(cname) : 0;
    const char *v = NULL;
    if (strncasecmp(p, name, nl) == 0 && (p[nl] == ':' || p[nl] == ' ')) v = p + nl;
    else if (cname && strncasecmp(p, cname, cl) == 0 && (p[cl] == ':' || p[cl] == ' ')) v = p + cl;
    if (!v) return false;
    while (*v == ' ') v++;
    if (*v != ':') return false;
    v++;
    while (*v == ' ' || *v == '\t') v++;
    *val = v;
    return true;
}

size_t sip_copy_headers(const char *msg, const char *name, const char *cname, char *out, size_t outsz)
{
    size_t n = 0;
    if (outsz) out[0] = '\0';
    const char *p = strstr(msg, "\r\n");
    if (!p) return 0;
    p += 2;
    while (*p && !(p[0] == '\r' && p[1] == '\n')) {
        const char *eol = strstr(p, "\r\n");
        if (!eol) break;
        const char *v;
        if (header_is(p, name, cname, &v)) {
            size_t vl = (size_t)(eol - v);
            size_t need = strlen(name) + 2 + vl + 2;
            if (n + need >= outsz) { if (outsz) out[0] = '\0'; return 0; }
            n += (size_t)snprintf(out + n, outsz - n, "%s: %.*s\r\n", name, (int)vl, v);
        }
        p = eol + 2;
    }
    return n;
}

size_t sip_response_vias(const char *msg, const char *src_ip, unsigned src_port, char *out, size_t outsz)
{
    char raw[1024];
    size_t n = sip_copy_headers(msg, "Via", "v", raw, sizeof(raw));
    if (!n) { if (outsz) out[0] = '\0'; return 0; }
    /* The top Via: the first entry of the first line ("Via: " is 5 chars). */
    const char *v = raw + 5;
    const char *eol = strstr(v, "\r\n");
    const char *end = eol;
    for (const char *q = v; q < eol; q++) if (*q == ',') { end = q; break; }
    /* sent-by host: after the protocol ("SIP/2.0/UDP "). */
    const char *h = v;
    while (h < end && *h != ' ') h++;
    while (h < end && *h == ' ') h++;
    const char *he = h;
    while (he < end && *he != ':' && *he != ';' && *he != ' ') he++;
    bool same_host = (size_t)(he - h) == strlen(src_ip) && strncmp(h, src_ip, (size_t)(he - h)) == 0;
    /* ";rport" without a value, as a whole parameter. */
    const char *rp = NULL;
    for (const char *q = v; q + 6 <= end; q++) {
        if (strncasecmp(q, ";rport", 6) == 0 && (q + 6 == end || q[6] == ';' || q[6] == ' ' || q[6] == ',')) {
            rp = q;
            break;
        }
    }
    bool has_received = false;
    for (const char *q = v; q + 10 <= end; q++) if (strncasecmp(q, ";received=", 10) == 0) has_received = true;
    size_t o = 0;
    int k;
#define PUT(...) do { k = snprintf(out + o, o < outsz ? outsz - o : 0, __VA_ARGS__); \
                      if (k < 0 || o + (size_t)k >= outsz) { if (outsz) out[0] = '\0'; return 0; } \
                      o += (size_t)k; } while (0)
    if (rp) {
        PUT("%.*s;rport=%u", (int)(rp - raw), raw, src_port);
        PUT("%.*s", (int)(end - (rp + 6)), rp + 6);
    } else {
        PUT("%.*s", (int)(end - raw), raw);
    }
    if (!has_received && (rp || !same_host)) PUT(";received=%s", src_ip);
    PUT("%s", end);
#undef PUT
    return o;
}

/* Splits a header value list at commas outside <> and quotes: calls back
 * with each trimmed entry. */
typedef void (*entry_fn)(const char *s, size_t n, void *ctx);
static void each_entry(const char *v, const char *e, entry_fn fn, void *ctx)
{
    bool in_uri = false, in_q = false;
    const char *s = v;
    for (const char *q = v; q <= e; q++) {
        if (q < e) {
            if (*q == '"' && !in_uri) in_q = !in_q;
            else if (!in_q && *q == '<') in_uri = true;
            else if (!in_q && *q == '>') in_uri = false;
        }
        if (q == e || (*q == ',' && !in_uri && !in_q)) {
            const char *a = s, *b = q;
            while (a < b && (*a == ' ' || *a == '\t')) a++;
            while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
            if (b > a) fn(a, (size_t)(b - a), ctx);
            s = q + 1;
        }
    }
}

#define ROUTE_MAX 8
typedef struct { const char *s[ROUTE_MAX]; size_t n[ROUTE_MAX]; int count; bool over; } entries_t;
static void add_entry(const char *s, size_t n, void *ctx)
{
    entries_t *e = ctx;
    if (e->count == ROUTE_MAX) { e->over = true; return; }
    e->s[e->count] = s;
    e->n[e->count++] = n;
}

bool sip_route_set(const char *msg, bool reverse, char *out, size_t outsz)
{
    if (outsz) out[0] = '\0';
    entries_t e = { .count = 0 };
    const char *p = strstr(msg, "\r\n");
    if (!p) return true;
    p += 2;
    while (*p && !(p[0] == '\r' && p[1] == '\n')) {
        const char *eol = strstr(p, "\r\n");
        if (!eol) break;
        const char *v;
        if (header_is(p, "Record-Route", NULL, &v)) each_entry(v, eol, add_entry, &e);
        p = eol + 2;
    }
    if (e.over) return false;
    size_t o = 0;
    for (int i = 0; i < e.count; i++) {
        int j = reverse ? e.count - 1 - i : i;
        int k = snprintf(out + o, outsz - o, "%s%.*s", i ? ", " : "", (int)e.n[j], e.s[j]);
        if (k < 0 || o + (size_t)k >= outsz) { out[0] = '\0'; return false; }
        o += (size_t)k;
    }
    return true;
}

void sip_route_request(const char *route_set, const char *target, char *ruri, size_t rurisz,
                       char *route_hdr, size_t hdrsz)
{
    route_hdr[0] = '\0';
    if (!route_set || !route_set[0]) {
        snprintf(ruri, rurisz, "%s", target);
        return;
    }
    entries_t e = { .count = 0 };
    each_entry(route_set, route_set + strlen(route_set), add_entry, &e);
    /* The first hop's URI, between < and >, or up to its first ';'. */
    const char *u = e.s[0], *ue = e.s[0] + e.n[0];
    const char *lt = memchr(u, '<', e.n[0]);
    if (lt) {
        u = lt + 1;
        const char *gt = memchr(u, '>', (size_t)(ue - u));
        if (gt) ue = gt;
    }
    bool lr = false;
    for (const char *q = u; q + 3 <= ue; q++)
        if (strncasecmp(q, ";lr", 3) == 0 && (q + 3 == ue || q[3] == ';' || q[3] == '=')) lr = true;
    if (lr) {
        snprintf(ruri, rurisz, "%s", target);
        int k = snprintf(route_hdr, hdrsz, "Route: %s\r\n", route_set);
        if (k < 0 || (size_t)k >= hdrsz) route_hdr[0] = '\0';
        return;
    }
    /* Strict router: it goes in the Request-URI; the target joins the end. */
    snprintf(ruri, rurisz, "%.*s", (int)(ue - u), u);
    size_t o = 0;
    int k = snprintf(route_hdr, hdrsz, "Route: ");
    o = k > 0 ? (size_t)k : 0;
    for (int i = 1; i < e.count && o < hdrsz; i++)
        o += (size_t)snprintf(route_hdr + o, hdrsz - o, "%.*s, ", (int)e.n[i], e.s[i]);
    if (o < hdrsz) o += (size_t)snprintf(route_hdr + o, hdrsz - o, "<%s>\r\n", target);
    if (o >= hdrsz) route_hdr[0] = '\0';
}

int sip_q850_cause(const char *msg)
{
    const char *p = strstr(msg, "\r\n");
    if (!p) return 0;
    p += 2;
    while (*p && !(p[0] == '\r' && p[1] == '\n')) {
        const char *eol = strstr(p, "\r\n");
        if (!eol) break;
        const char *v;
        if (header_is(p, "Reason", NULL, &v)) {
            /* One header may hold several, comma-separated: protocol;params. */
            while (v < eol) {
                const char *end = memchr(v, ',', (size_t)(eol - v));
                if (!end) end = eol;
                if (end - v >= 5 && strncasecmp(v, "Q.850", 5) == 0) {
                    for (const char *q = v + 5; q < end; q++) {
                        if (*q != ';') continue;
                        q++;
                        while (q < end && *q == ' ') q++;
                        if (end - q > 6 && strncasecmp(q, "cause", 5) == 0) {
                            const char *e = q + 5;
                            while (e < end && *e == ' ') e++;
                            if (e < end && *e == '=') {
                                int c = atoi(e + 1);
                                if (c > 0 && c < 128) return c;
                            }
                        }
                    }
                }
                v = end + 1;
                while (v < eol && (*v == ' ' || *v == '\t')) v++;
            }
        }
        p = eol + 2;
    }
    return 0;
}
