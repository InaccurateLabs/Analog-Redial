/*
 * voip.c — minimal embedded SIP/RTP user agent (the real backend).
 *
 * A hand-rolled SIP UA aimed squarely at "register to a LAN Asterisk and do
 * G.711 calls" -- no TLS/SRTP, no proxies, no forking. One UDP socket on
 * :5060 handles signaling for both lines; media is RTP/PCMU via rtp.c bridged
 * to the audio component. Digest auth (MD5, qop=auth) is supported.
 *
 * Scope on purpose (fallback is ESP-ADF esp_sip if this proves too limited):
 *   REGISTER (+refresh), outbound INVITE, inbound INVITE, ACK, BYE, CANCEL,
 *   200/486/487/603 responses, single audio stream per line.
 *
 * Over UDP the INVITE transactions resend as RFC 3261 says: our INVITE until
 * a response (Timer A), our final answer to an INVITE until its ACK (Timer G),
 * our ACK again for each repeated 2xx. BYE, CANCEL and the unregistering
 * REGISTER resend on their own until answered (req_retx_t).
 * One lock (s_lock) covers all of it, for the SIP task and the API callers.
 *
 * Config lives in NVS ("voip" namespace): server + per-line user/password.
 *
 * Home-network calls: a line can also have a "home number" (set by the
 * homecall component). Another board on the same network INVITEs it
 * directly -- no server, no registration, no auth -- and this board dials
 * peers the same way (voip_dial_local). Such a dialog sends to the peer's
 * address instead of the server's, and is identified as <number>@<our IP>.
 */
#include "voip.h"
#include "rtp.h"
#include "rtp_event.h"
#include "sip_util.h"
#include "audio.h"
#include "wifi.h"
#include "board.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "mdns.h"
#include "mbedtls/md5.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "voip";

#define SIP_PORT        5060
#define NLINES          2
#define VOIP_NVS_NS     "voip"
#define REG_EXPIRES     120        /* seconds; refresh at half */
#define REG_RETRY_S     5          /* safety-net retry if a REGISTER round trip goes unanswered */
#define REG_FAIL_BACKOFF_S 120     /* retry interval after a DEFINITIVE rejection (401 even with
                                    * correct-looking auth) -- REG_RETRY_S is for silence/packet
                                    * loss, not this: retrying unchanged bad credentials every 5s
                                    * forever just hammers the server and, worse, was observed to
                                    * starve this device's own WiFi/UDP stack badly enough to hang
                                    * the web UI. */
#define REG_AUTH_RETRY_SAFETY_S 20 /* safety-net for the authenticated retry specifically --
                                    * longer than REG_RETRY_S so a slow (not lost) 401/200 on a
                                    * lossy link doesn't get raced by the periodic safety-net
                                    * resetting reg_auth_tries before that response is even
                                    * processed, which was silently defeating REG_FAIL_BACKOFF_S
                                    * above (see send_register()'s doc comment). */
#define REG_MAX_BACKOFF_S 300      /* other failures: 5, 10, 20... s, up to this */
#define MSG_MAX         2048   /* room for proxies' Via and Record-Route headers */
/* How long an outbound INVITE may wait (see invite_deadline_us). The dial-tone
 * hotline must answer at once (Asterisk's Answer()), and the board's own dial
 * tone covers the wait, so 3 s is plenty before falling back to local dialing.
 * Other calls only need *some* response within RFC 3261's Timer B (32 s);
 * after a 1xx they may ring for as long as the far end likes. */
#define INVITE_HOTLINE_MS   3000
#define INVITE_NORESP_MS    32000
/* A cancelled or timed-out INVITE is remembered this long, so a 2xx that
 * crosses our CANCEL still gets its ACK and a BYE (see zombie_t). */
#define ZOMBIE_MS           32000
/* RFC 3261 timers: T1 is the round-trip estimate, T2 the longest gap between
 * resends of a response, 64*T1 how long a transaction lasts. */
#define T1_MS               500
#define T2_MS               4000
#define TXN_MS              (64 * T1_MS)
/* Incoming messages land in a heap buffer this big. An INVITE listing many
 * codecs can pass MSG_MAX; one that doesn't fit is refused, not cut short. */
#define RX_MAX              3072
#define ALLOW_HDR "Allow: INVITE, ACK, BYE, CANCEL, OPTIONS, INFO, UPDATE, NOTIFY\r\n"

typedef enum { CALL_IDLE = 0, CALL_OUTGOING, CALL_INCOMING, CALL_ACTIVE } call_state_t;

typedef struct {
    /* account / registration */
    char user[32];
    char pass[48];
    bool enabled;
    bool registered;
    uint32_t reg_cseq;
    int64_t  reg_refresh_at_us;   /* 0 = not scheduled */
    uint8_t  reg_auth_tries;      /* answers to fresh challenges since the last scheduled send */
    uint8_t  reg_fails;           /* failed REGISTERs in a row, for the back-off */
    int      reg_expires;         /* the registration time we ask for (raised by a 423) */
    /* Registration has its own Call-ID and From tag, kept for as long as the
     * account is (RFC 3261 10.2): a call's are its own. */
    char     reg_call_id[40];
    char     reg_tag[24];

    /* current dialog */
    call_state_t state;
    char     call_id[80];
    char     from_tag[24];
    char     to_tag[80];          /* peer's tag */
    uint32_t cseq;
    char     branch[40];          /* INVITE transaction branch (for ACK/CANCEL) */
    char     remote_target[128];  /* peer Contact URI for in-dialog requests */
    char     remote_uri[96];      /* the URI we INVITEd / the peer's From URI */
    char     remote_name[40];     /* caller-ID display name, "" if none sent */
    char     peer_rtp_ip[16];
    uint16_t peer_rtp_port;
    uint8_t  call_auth_tries;     /* this call's answers to challenges */
    char     dial_uri[96];        /* for resending INVITE after a 401 */
    bool     local_call;          /* a home-network call: peer is a board, not the server */
    bool     hotline;             /* the SIP pass-through dial-tone call (voip_dial_exten()) */
    int64_t  invite_deadline_us;  /* CALL_OUTGOING: give up (CANCEL) at this time; 0 = none */
    int      peer_event_pt;       /* inbound call: the offer's telephone-event PT, -1 = none */
    /* Our SDP for this call (RFC 3264 8): one session ID for the whole call,
     * its version bumped only when what we say changes. 0 = no call yet. */
    uint32_t sdp_id, sdp_ver;
    int      sdp_ev_pt;           /* telephone-event PT in our SDP, -1 = left out */
    sdp_dir_t sdp_dir;            /* the direction we give */
    int      last_result;         /* last outbound call: 200, a SIP code, or VOIP_RESULT_* */
    int      last_cause;          /* its failure's Q.850 cause (Reason header), 0 if none */
    bool     rang;                /* outbound: VOIP_EV_RINGING sent */
    bool     early_media;         /* outbound: RTP up from a 183's SDP, before the answer */
    bool     offer_pending;       /* our 200 to a re-INVITE without SDP made the offer: the ACK answers */
    struct sockaddr_in dest;      /* where this dialog's requests go */
    char     home[12];            /* this line's home-network number ("" = none) */

    /* where to send responses for the most recent inbound request in-dialog */
    struct sockaddr_in reply_addr;
    /* saved inbound-request headers, to build responses */
    char     in_via[640];         /* every Via, as "Via: ...\r\n" lines, the top one stamped */
    char     in_rr[512];          /* the INVITE's Record-Route lines, echoed in 18x and 2xx */
    /* The dialog's route set (RFC 3261 12.1), "<uri>, <uri>": Route headers
     * for our BYE and 2xx ACK, through any proxy that asked to stay in the
     * path. "" straight to the server or another board. */
    char     route[512];
    char     in_from[160];
    char     in_to[224];          /* with our tag appended */
    uint32_t in_cseq;
} line_t;

static line_t         s_l[NLINES];
static voip_event_cb  s_cb;
static void          *s_ctx;
static int            s_sock = -1;
static char           s_server[64];
static char           s_server_ip[16];
static struct sockaddr_in s_server_addr;
static char           s_myip[16];
static TaskHandle_t   s_task;
/* Master on/off for the whole VoIP subsystem, independent of whether a
 * server/credentials are configured -- see voip_is_enabled()'s doc comment
 * in voip.h. Distinct from the per-line line_t.enabled above (which tracks
 * whether that line's own SIP account is active -- currently always true,
 * never exposed in the UI). This one gates the whole feature: sip_task()
 * checks it once at boot the same way it already checks "is a server even
 * configured", so flipping this takes effect on reboot, matching every
 * other VoIP setting. Defaults to true so upgrading/updating a board that
 * already has working VoIP doesn't silently turn it off -- the checkbox is
 * how you turn it off going forward, not an opt-in to turn it on. */
static bool           s_voip_enabled = true;
/* Shared "setup" secret, per board -- see voip_setup_password()'s doc
 * comment in voip.h. Stored alongside the rest of the VoIP config since it
 * started life there (as the auto-provisioner's password); kept there since
 * there's no better home for a lone per-board secret. */
static char           s_setup_pass[80];

/* SIP pass-through settings (voip_pt_get()), per line, plus the board-wide
 * fallback. Read at each off-hook, so a change applies at once. */
static voip_pt_cfg_t  s_pt[NLINES] = {
    { .mode = VOIP_DIAL_LOCAL, .hotline = "dialtone", .escape = "" },
    { .mode = VOIP_DIAL_LOCAL, .hotline = "dialtone", .escape = "" },
};
static bool           s_pt_fallback = true;

/* The SIP task and the callers of the public API (the telephony task, the
 * console) both change s_l[] and the transaction state below. Recursive, so a
 * locked helper can call another. */
static SemaphoreHandle_t s_lock;
static void lock(void)   { if (s_lock) xSemaphoreTakeRecursive(s_lock, portMAX_DELAY); }
static void unlock(void) { if (s_lock) xSemaphoreGiveRecursive(s_lock); }

/* ---------- small helpers ---------- */

static void emit(int line, voip_event_type_t type, const char *peer)
{
    if (!s_cb) return;
    voip_event_t ev = { .line = line, .type = type };
    if (peer) strncpy(ev.peer, peer, sizeof(ev.peer) - 1);
    s_cb(&ev, s_ctx);
}

/* Who we are in a dialog: the SIP account at the server, or the home number
 * at our own address for a call between boards. */
static const char *my_user(const line_t *L) { return L->local_call ? L->home : L->user; }
static const char *my_host(const line_t *L) { return L->local_call ? s_myip : s_server; }

static void rand_hex(char *out, size_t n)
{
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n - 1; i++) out[i] = hx[esp_random() & 0xF];
    out[n - 1] = '\0';
}

static void md5_hex(const char *in, char *out33)
{
    uint8_t d[16];
    mbedtls_md5((const unsigned char *)in, strlen(in), d);
    for (int i = 0; i < 16; i++) sprintf(out33 + i * 2, "%02x", d[i]);
    out33[32] = '\0';
}

/* Copy a header's value (first match, full or compact name) into out, up to
 * CRLF. Case-insensitive on the header name. */
static bool get_header(const char *msg, const char *name, const char *cname,
                       char *out, size_t outsz)
{
    /* Always a valid string, even when the header is missing: callers parse
     * the result unconditionally, and a malformed packet without (say) a
     * CSeq used to leave them reading uninitialized stack memory. */
    out[0] = '\0';
    size_t nl = strlen(name), cl = cname ? strlen(cname) : 0;
    for (const char *p = msg; *p; ) {
        const char *eol = strstr(p, "\r\n");
        if (!eol) break;
        bool match = (strncasecmp(p, name, nl) == 0 && p[nl] == ':');
        size_t skip = nl;
        if (!match && cname && strncasecmp(p, cname, cl) == 0 && p[cl] == ':') { match = true; skip = cl; }
        if (match) {
            const char *v = p + skip + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t len = (size_t)(eol - v);
            if (len >= outsz) len = outsz - 1;
            memcpy(out, v, len);
            out[len] = '\0';
            return true;
        }
        p = eol + 2;
        if (p[0] == '\r' && p[1] == '\n') break; /* end of headers */
    }
    return false;
}

/* Extract a ";tag=..." value from a From/To header value. */
static void get_tag(const char *hdrval, char *out, size_t outsz)
{
    out[0] = '\0';
    const char *t = strstr(hdrval, "tag=");
    if (!t) return;
    t += 4;
    size_t i = 0;
    while (t[i] && t[i] != ';' && t[i] != '>' && t[i] != ' ' && i < outsz - 1) { out[i] = t[i]; i++; }
    out[i] = '\0';
}

/* Angle-bracketed URI from a Contact/To value: <sip:...> -> sip:... */
/* Caller-ID name from a From/To header value: the display name that precedes
 * the <sip:...> URI, quoted ("Max Phone" <sip:...>) or bare (Max <sip:...>).
 * Yields "" when there's no display name at all -- plenty of UAs send a bare
 * URI, and this firmware's own outbound INVITEs did until recently -- so
 * callers must treat "no name" as normal and fall back to the number. */
static void get_display_name(const char *hdrval, char *out, size_t outsz)
{
    out[0] = '\0';
    while (*hdrval == ' ' || *hdrval == '\t') hdrval++;

    if (*hdrval == '"') {
        hdrval++;
        size_t i = 0;
        while (*hdrval && *hdrval != '"' && i < outsz - 1) {
            if (*hdrval == '\\' && hdrval[1]) hdrval++; /* quoted-pair escape */
            out[i++] = *hdrval++;
        }
        out[i] = '\0';
        return;
    }

    /* Unquoted: everything before '<', trailing whitespace trimmed. No '<'
     * at all means the header is a bare URI (no display name) -- not a name,
     * so leave the result empty rather than returning "sip:1066@host". */
    const char *lt = strchr(hdrval, '<');
    if (!lt) return;
    size_t n = (size_t)(lt - hdrval);
    while (n > 0 && (hdrval[n - 1] == ' ' || hdrval[n - 1] == '\t')) n--;
    if (n > outsz - 1) n = outsz - 1;
    memcpy(out, hdrval, n);
    out[n] = '\0';
}

/* User part of a SIP URI: "sip:1066@host:port" -> "1066". Falls back to
 * copying the whole thing when there's no user@ to extract. */
static void uri_user(const char *uri, char *out, size_t outsz)
{
    const char *s = strchr(uri, ':');
    s = s ? s + 1 : uri;
    size_t i = 0;
    while (s[i] && s[i] != '@' && i < outsz - 1) { out[i] = s[i]; i++; }
    out[i] = '\0';
}

static void get_uri(const char *hdrval, char *out, size_t outsz)
{
    const char *a = strchr(hdrval, '<');
    if (a) {
        a++;
        size_t i = 0;
        while (*a && *a != '>' && i < outsz - 1) out[i++] = *a++;
        out[i] = '\0';
    } else {
        strncpy(out, hdrval, outsz - 1);
        out[outsz - 1] = '\0';
        char *sp = strpbrk(out, " ;");
        if (sp) *sp = '\0';
    }
}

/* Remote RTP endpoint from an SDP body (c=IN IP4 <ip>, m=audio <port> ...). */
static bool parse_sdp(const char *msg, char *ip, size_t ipsz, uint16_t *port)
{
    const char *body = strstr(msg, "\r\n\r\n");
    if (!body) return false;
    body += 4;
    const char *c = strstr(body, "c=IN IP4 ");
    const char *m = strstr(body, "m=audio ");
    if (!c || !m) return false;
    c += 9;
    size_t i = 0;
    while (c[i] && c[i] != '\r' && c[i] != '\n' && i < ipsz - 1) { ip[i] = c[i]; i++; }
    ip[i] = '\0';
    *port = (uint16_t)atoi(m + 8);
    return (*port != 0 && ip[0]);
}

/* ---------- digest auth ---------- */

/* A challenge we answer: the registrar's is kept and reused on refreshes,
 * with nc counting up (RFC 2617 3.2.2), until it says the nonce is stale. */
typedef struct {
    sip_challenge_t ch;
    bool     proxy;       /* 407: answer in Proxy-Authorization */
    uint32_t nc;
} digest_t;
static digest_t s_reg_dg[NLINES];

/* Takes the challenge in a 401 or 407. False, logged, if there's none we can
 * answer; *stale says whether the server only let the nonce expire. */
static bool digest_take(digest_t *d, const char *msg, int code, bool *stale, int line, const char *what)
{
    char www[600];
    bool proxy = code == 407;
    *stale = false;
    if (!get_header(msg, proxy ? "Proxy-Authenticate" : "WWW-Authenticate", NULL, www, sizeof(www)) &&
        !get_header(msg, proxy ? "WWW-Authenticate" : "Proxy-Authenticate", NULL, www, sizeof(www))) {
        ESP_LOGW(TAG, "line %d: %s got %d with no challenge in it", line, what, code);
        d->ch.nonce[0] = '\0';
        return false;
    }
    char alg[24];
    sip_chal_err_t e = sip_challenge_parse(www, &d->ch, alg, sizeof(alg));
    if (e != SIP_CHAL_OK) {
        ESP_LOGW(TAG, "line %d: can't answer the server's %s challenge: %s%s", line, what,
                 e == SIP_CHAL_ALGORITHM ? "it wants algorithm " :
                 e == SIP_CHAL_QOP ? "it wants qop=auth-int" :
                 e == SIP_CHAL_TOO_LONG ? "its realm, nonce or opaque is too long" : "it isn't Digest",
                 e == SIP_CHAL_ALGORITHM ? alg : "");
        d->ch.nonce[0] = '\0';
        return false;
    }
    d->proxy = proxy;
    d->nc = 0;
    *stale = d->ch.stale;
    return true;
}

/* The Authorization (or Proxy-Authorization) header line answering d, with
 * its CRLF; "" if it doesn't fit. */
static void digest_header(digest_t *d, const char *user, const char *pass, const char *method,
                          const char *uri, char *out, size_t outsz)
{
    char ha1[33], ha2[33], resp[33], cnonce[17], nc[9] = "", tmp[512];
    rand_hex(cnonce, sizeof(cnonce));
    snprintf(tmp, sizeof(tmp), "%s:%s:%s", user, d->ch.realm, pass);
    md5_hex(tmp, ha1);
    if (d->ch.sess) {   /* MD5-sess: HA1 = MD5(MD5(user:realm:pass):nonce:cnonce) */
        snprintf(tmp, sizeof(tmp), "%s:%s:%s", ha1, d->ch.nonce, cnonce);
        md5_hex(tmp, ha1);
    }
    snprintf(tmp, sizeof(tmp), "%s:%s", method, uri);
    md5_hex(tmp, ha2);
    if (d->ch.qop_auth) {   /* MD5(HA1:nonce:nc:cnonce:qop:HA2) */
        d->nc++;
        snprintf(nc, sizeof(nc), "%08lx", (unsigned long)d->nc);
        snprintf(tmp, sizeof(tmp), "%s:%s:%s:%s:auth:%s", ha1, d->ch.nonce, nc, cnonce, ha2);
    } else {                /* MD5(HA1:nonce:HA2) */
        snprintf(tmp, sizeof(tmp), "%s:%s:%s", ha1, d->ch.nonce, ha2);
    }
    md5_hex(tmp, resp);
    size_t n = 0;
    int k = snprintf(out, outsz,
        "%s: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", response=\"%s\", algorithm=%s",
        d->proxy ? "Proxy-Authorization" : "Authorization", user, d->ch.realm, d->ch.nonce, uri, resp,
        d->ch.sess ? "MD5-sess" : "MD5");
    if (k > 0) n = (size_t)k;
    if (n < outsz && d->ch.qop_auth)
        n += (size_t)snprintf(out + n, outsz - n, ", qop=auth, nc=%s, cnonce=\"%s\"", nc, cnonce);
    else if (n < outsz && d->ch.sess)
        n += (size_t)snprintf(out + n, outsz - n, ", cnonce=\"%s\"", cnonce);
    if (n < outsz && d->ch.opaque[0])
        n += (size_t)snprintf(out + n, outsz - n, ", opaque=\"%s\"", d->ch.opaque);
    if (n < outsz) n += (size_t)snprintf(out + n, outsz - n, "\r\n");
    if (k <= 0 || n >= outsz) out[0] = '\0';
}

/* ---------- outbound signaling ---------- */

static void udp_send(const char *msg, const struct sockaddr_in *to)
{
    sendto(s_sock, msg, strlen(msg), 0, (const struct sockaddr *)to, sizeof(*to));
}

/* A request that ends something -- BYE, CANCEL, the unregistering
 * REGISTER -- is sent again (0.5, 1, 2 and 4 s later) until a final
 * response to it arrives: over UDP a single lost one would leave the other
 * phone in the call, still ringing, or still sending calls here. Slots
 * 0..NLINES-1 are each line's BYE or CANCEL; NLINES.. its unregister. */
#define BYE_RETX_MAX 1024
#define RETX_SLOTS   (2 * NLINES)

/* The messages kept for resending below live on the heap only while they're
 * kept: held in fixed buffers they took ~15 KB of RAM even with no call, and
 * the web server and Wi-Fi need that headroom (pages stalled mid-send). */
static void keep_free(char **slot) { free(*slot); *slot = NULL; }
static bool keep_msg(char **slot, const char *msg)
{
    keep_free(slot);
    *slot = strdup(msg);
    if (!*slot) ESP_LOGW(TAG, "no memory to keep a %u-byte message for resending", (unsigned)strlen(msg));
    return *slot != NULL;
}

typedef struct {
    char              *msg;
    struct sockaddr_in to;
    char               callid[80];
    char               method[12];
    int64_t            next_us;
    volatile int       left;
} req_retx_t;
static req_retx_t s_retx[RETX_SLOTS];

static void retx_arm(int slot, const char *msg, const struct sockaddr_in *to, const char *callid,
                     const char *method)
{
    if (slot < 0 || slot >= RETX_SLOTS || strlen(msg) >= BYE_RETX_MAX) return;
    req_retx_t *b = &s_retx[slot];
    b->left = 0;
    if (!keep_msg(&b->msg, msg)) return;
    b->to = *to;
    strlcpy(b->callid, callid, sizeof(b->callid));
    strlcpy(b->method, method, sizeof(b->method));
    b->next_us = esp_timer_get_time() + 500000;
    b->left = 4;
}

static void retx_tick(int64_t now)
{
    for (int i = 0; i < RETX_SLOTS; i++) {
        req_retx_t *b = &s_retx[i];
        if (b->left <= 0) { if (b->msg) keep_free(&b->msg); continue; }
        if (now < b->next_us) continue;
        udp_send(b->msg, &b->to);
        b->left--;
        b->next_us = now + ((int64_t)500000 << (4 - b->left));   /* then 1, 2 and 4 s apart */
    }
}

/* A final response to one of them: stop. */
static void retx_answered(const char *callid, const char *method)
{
    for (int i = 0; i < RETX_SLOTS; i++)
        if (s_retx[i].left > 0 && !strcmp(s_retx[i].callid, callid) && !strcmp(s_retx[i].method, method))
            s_retx[i].left = 0;
}

/* An outbound INVITE we gave up on (hung up while it rang, or its answer
 * timed out) after sending CANCEL. The far end may have answered just before
 * the CANCEL arrived: its 2xx then still needs an ACK and, since nobody is
 * there any more, a BYE -- otherwise the PBX keeps a stray call up (and, for
 * the dial-tone hotline, sits in DISA until its own timeout). A final non-2xx
 * (the usual 487 for the CANCEL) needs its ACK too, or it is resent. */
typedef struct {
    char               call_id[80];
    char               from_tag[24];
    char               from_uri[128];
    char               branch[40];
    char               dial_uri[96];
    struct sockaddr_in dest;
    uint32_t           cseq;
    int64_t            until_us;
    bool               bye_sent;
} zombie_t;
static zombie_t s_zombie[NLINES];

/* Our outbound INVITE, kept to resend over UDP (RFC 3261 Timer A: 0.5, 1, 2 s
 * ...) until any response to it arrives. invite_deadline_us is Timer B. */
typedef struct {
    char    *msg;
    bool     active;
    uint32_t interval_ms;
    int64_t  next_us;
} inv_retx_t;
static inv_retx_t s_inv[NLINES];

/* The ACK we sent for a 2xx. If it's lost the far end resends its 2xx, and
 * every copy needs this ACK again (RFC 3261 13.2.2.4), or the far end gives up
 * on the call after 32 s. */
typedef struct {
    char    *msg;
    char     call_id[80];
    uint32_t cseq;
    struct sockaddr_in to;
    int64_t  until_us;
} ack_keep_t;
static ack_keep_t s_ack[NLINES];

/* Our final response to an inbound INVITE (200 answering it or a re-INVITE,
 * 603, 487), resent until its ACK arrives (Timer G: 0.5, 1, 2, 4, 4 ... s) and
 * kept for 64*T1 so a resent INVITE gets the same answer again rather than
 * looking like a new call. A 2xx that's never ACKed ends the call with a BYE
 * (RFC 3261 13.3.1.4). */
typedef struct {
    char    *msg;             /* set while call_id is */
    char     call_id[80];     /* "" = none */
    uint32_t cseq;
    struct sockaddr_in to;
    bool     is_2xx;
    bool     retx;            /* still waiting for the ACK */
    uint32_t interval_ms;
    int64_t  next_us;
    int64_t  until_us;
} ist_t;
static ist_t s_ist[NLINES];

/* One REGISTER (expires 0 removes the binding). */
/* Our outgoing messages are built here, not on the stack: several are sent
 * from other tasks' (smaller) stacks through the public API, and all of
 * them under the lock, one at a time. */
static char s_tx[MSG_MAX];

static void register_send(const char *server, const struct sockaddr_in *to, const char *user,
                          const char *tag, const char *call_id, uint32_t cseq, int expires,
                          const char *auth_hdr)
{
    char branch[40]; rand_hex(branch, sizeof(branch));
    char *buf = s_tx;   /* static: see s_tx */
    int n = snprintf(buf, MSG_MAX,
        "REGISTER sip:%s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%s;rport\r\n"
        "Max-Forwards: 70\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %u REGISTER\r\n"
        "Contact: <sip:%s@%s:%d>\r\n"
        "Expires: %d\r\n"
        ALLOW_HDR
        "User-Agent: RotaryPhone-ESP32\r\n"
        "%s"
        "Content-Length: 0\r\n\r\n",
        server, s_myip, SIP_PORT, branch,
        user, server, tag,
        user, server,
        call_id, (unsigned)cseq,
        user, s_myip, SIP_PORT,
        expires,
        auth_hdr ? auth_hdr : "");
    if (n > 0 && n < (int)MSG_MAX) udp_send(buf, to);
}

/* auth: answer the registrar's last challenge, if we have one, so a refresh
 * needs one round trip instead of two. */
static void send_register(int line, bool auth, int safety_net_s)
{
    line_t *L = &s_l[line];
    if (!L->reg_call_id[0]) {
        rand_hex(L->reg_call_id, sizeof(L->reg_call_id));
        rand_hex(L->reg_tag, sizeof(L->reg_tag));
    }
    if (!L->reg_expires) L->reg_expires = REG_EXPIRES;
    L->reg_cseq++;
    char ah[768] = "";
    if (auth && s_reg_dg[line].ch.nonce[0]) {
        char uri[80];
        snprintf(uri, sizeof(uri), "sip:%s", s_server);
        digest_header(&s_reg_dg[line], L->user, L->pass, "REGISTER", uri, ah, sizeof(ah));
    }
    register_send(s_server, &s_server_addr, L->user, L->reg_tag, L->reg_call_id, L->reg_cseq,
                  L->reg_expires, ah);
    /* Safety-net retry: REGISTER's 401-challenge/authenticated-retry dance
     * is two UDP round trips with no reliability of its own -- if any leg
     * (this send, the 401, the retry, or the final 200 OK) gets lost, there
     * was previously no fallback at all: reg_refresh_at_us only ever got
     * (re)armed by handle_response()'s 200 OK case, so a single dropped
     * packet silently stopped every future refresh forever, while
     * `registered` stayed true locally (never corrected) until reboot --
     * exactly what happened to a board that had been up 35 minutes with no
     * indication anything was wrong. Arming a retry on every send,
     * unconditionally, means a lost packet self-heals instead of needing a
     * power cycle; an actual 200 OK below overrides this with the real
     * REG_EXPIRES/2 interval.
     *
     * `safety_net_s` differs by call site on purpose: the bare (challenge)
     * send uses the short REG_RETRY_S, but the authenticated retry (sent
     * from handle_response()'s 401 handler) needs longer -- on a lossy link,
     * REG_RETRY_S can elapse before that retry's OWN response comes back,
     * and this same periodic path is what resets reg_auth_tries to 0
     * to try again. If that happens before the retry's 401/200 is even
     * processed, reg_auth_tries never gets past 0 when a second 401
     * actually arrives, so handle_response()'s "definitive rejection, back
     * off" branch can never fire -- seen live: a bad password produced a
     * 401 every ~5-9s forever instead of the intended one-shot-then-120s-
     * backoff, and that storm alone was enough to starve the web UI again. */
    L->reg_refresh_at_us = esp_timer_get_time() + (int64_t)safety_net_s * 1000000;
}

/* A new call's SDP: a fresh session ID, version 1. */
static void sdp_new_call(line_t *L, int event_pt, sdp_dir_t dir)
{
    L->sdp_id = (esp_random() & 0x7FFFFFFF) | 1;
    L->sdp_ver = 1;
    L->sdp_ev_pt = event_pt;
    L->sdp_dir = dir;
}

/* Media goes the way our SDP direction says: sendonly sends, recvonly receives. */
static void rtp_apply_direction(int line, sdp_dir_t ours)
{
    rtp_set_direction(line, ours == SDP_SENDRECV || ours == SDP_SENDONLY,
                      ours == SDP_SENDRECV || ours == SDP_RECVONLY);
}

static void send_invite(int line, const char *auth_hdr)
{
    line_t *L = &s_l[line];
    L->cseq++;
    /* A resend after a 401 offers the same SDP. */
    if (!L->sdp_id) sdp_new_call(L, 101, SDP_SENDRECV);
    char sdp[400];
    int slen = sdp_build(sdp, sizeof(sdp), L->sdp_id, L->sdp_ver, s_myip, rtp_local_port(line),
                         L->sdp_ev_pt, L->sdp_dir);
    /* Outbound caller ID: the board's own name ("MaxPhone"), as the From
     * display name -- this is what shows up on the callee's screen and in
     * the PBX's CDR. Quoted per RFC 3261, with any embedded quote/backslash
     * dropped rather than escaped, since a board name is user-settable and
     * an unescaped one would corrupt the header. */
    char bname[32], cid[40] = "";
    board_name_get(bname, sizeof(bname));
    size_t ci = 0;
    for (size_t i = 0; bname[i] && ci < sizeof(cid) - 4; i++) {
        if (bname[i] == '"' || bname[i] == '\\') continue;
        cid[ci++] = bname[i];
    }
    cid[ci] = '\0';

    char *buf = s_tx;   /* static: see s_tx */
    int n = snprintf(buf, MSG_MAX,
        "INVITE %s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%s;rport\r\n"
        "Max-Forwards: 70\r\n"
        "From: \"%s\" <sip:%s@%s>;tag=%s\r\n"
        "To: <%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %u INVITE\r\n"
        "Contact: <sip:%s@%s:%d>\r\n"
        "%s"
        ALLOW_HDR
        "Content-Type: application/sdp\r\n"
        "User-Agent: RotaryPhone-ESP32\r\n"
        "Content-Length: %d\r\n\r\n%s",
        L->dial_uri,
        s_myip, SIP_PORT, L->branch,
        cid, my_user(L), my_host(L), L->from_tag,
        L->dial_uri,
        L->call_id, (unsigned)L->cseq,
        my_user(L), s_myip, SIP_PORT,
        auth_hdr ? auth_hdr : "",
        slen, sdp);
    if (n > 0 && n < (int)MSG_MAX) {
        udp_send(buf, &L->dest);
        inv_retx_t *r = &s_inv[line];
        r->active = keep_msg(&r->msg, buf);
        r->interval_ms = T1_MS;
        r->next_us = esp_timer_get_time() + (int64_t)T1_MS * 1000;
    }
}

/* Cancels our own outstanding INVITE (call still ringing, not yet
 * answered). Per RFC 3261 SS9.1, unlike BYE (a new transaction), CANCEL
 * MUST reuse the exact same Via branch and CSeq number as the INVITE it's
 * cancelling -- L->branch/L->cseq are still exactly what send_invite() set
 * them to, since nothing touches them again before a final response. */
static void send_cancel(int line)
{
    line_t *L = &s_l[line];
    char *buf = s_tx;   /* static: see s_tx */
    int n = snprintf(buf, MSG_MAX,
        "CANCEL %s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%s;rport\r\n"
        "Max-Forwards: 70\r\n"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <%s>%s%s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %u CANCEL\r\n"
        "Content-Length: 0\r\n\r\n",
        L->dial_uri,
        s_myip, SIP_PORT, L->branch,
        my_user(L), my_host(L), L->from_tag,
        L->dial_uri, L->to_tag[0] ? ";tag=" : "", L->to_tag,
        L->call_id, (unsigned)L->cseq);
    if (n > 0 && n < (int)MSG_MAX) {
        udp_send(buf, &L->dest);
        retx_arm(line, buf, &L->dest, L->call_id, "CANCEL");
    }
}

/* ACK. For a 2xx it's a new transaction (fresh branch) to the peer's target;
 * for a non-2xx final it must reuse the INVITE's Via branch. */
static void send_ack(int line, bool twoxx)
{
    line_t *L = &s_l[line];
    char newbranch[40];
    const char *branch = L->branch;
    if (twoxx) { rand_hex(newbranch, sizeof(newbranch)); branch = newbranch; }
    /* A 2xx's ACK is in the dialog and follows its route set; a non-2xx's
     * goes where the INVITE went (17.1.1.3). */
    char ruri[160], route[600] = "";
    const char *target = L->remote_target[0] ? L->remote_target : L->dial_uri;
    if (twoxx) sip_route_request(L->route, target, ruri, sizeof(ruri), route, sizeof(route));
    else strlcpy(ruri, L->dial_uri, sizeof(ruri));
    char *buf = s_tx;   /* static: see s_tx */
    int n = snprintf(buf, MSG_MAX,
        "ACK %s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%s;rport\r\n"
        "Max-Forwards: 70\r\n"
        "%s"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <%s>;tag=%s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %u ACK\r\n"
        "Content-Length: 0\r\n\r\n",
        ruri,
        s_myip, SIP_PORT, branch, route,
        my_user(L), my_host(L), L->from_tag,
        L->remote_uri, L->to_tag,
        L->call_id, (unsigned)L->cseq);
    if (n <= 0 || n >= (int)MSG_MAX) return;
    udp_send(buf, &L->dest);
    if (twoxx && n < BYE_RETX_MAX) {
        ack_keep_t *a = &s_ack[line];
        if (!keep_msg(&a->msg, buf)) return;
        strlcpy(a->call_id, L->call_id, sizeof(a->call_id));
        a->cseq = L->cseq;
        a->to = L->dest;
        a->until_us = esp_timer_get_time() + (int64_t)TXN_MS * 1000;
    }
}

/* A repeat of a 2xx we already ACKed: ACK it again. True if it was one. */
static bool ack_resend(const char *callid, uint32_t cseq)
{
    int64_t now = esp_timer_get_time();
    for (int i = 0; i < NLINES; i++) {
        ack_keep_t *a = &s_ack[i];
        if (!a->msg || now >= a->until_us || a->cseq != cseq || strcmp(a->call_id, callid) != 0) continue;
        udp_send(a->msg, &a->to);
        ESP_LOGI(TAG, "line %d: 2xx repeated -- our ACK was lost, sent it again", i);
        return true;
    }
    return false;
}

static void send_bye(int line)
{
    line_t *L = &s_l[line];
    char branch[40]; rand_hex(branch, sizeof(branch));
    L->cseq++;
    char ruri[160], route[600];
    sip_route_request(L->route, L->remote_target[0] ? L->remote_target : L->remote_uri,
                      ruri, sizeof(ruri), route, sizeof(route));
    char *buf = s_tx;   /* static: see s_tx */
    int n = snprintf(buf, MSG_MAX,
        "BYE %s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%s;rport\r\n"
        "Max-Forwards: 70\r\n"
        "%s"
        "From: <sip:%s@%s>;tag=%s\r\n"
        "To: <%s>;tag=%s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %u BYE\r\n"
        "Content-Length: 0\r\n\r\n",
        ruri,
        s_myip, SIP_PORT, branch, route,
        my_user(L), my_host(L), L->from_tag,
        L->remote_uri, L->to_tag,
        L->call_id, (unsigned)L->cseq);
    if (n > 0 && n < (int)MSG_MAX) {
        udp_send(buf, &L->dest);
        retx_arm(line, buf, &L->dest, L->call_id, "BYE");
    }
}

/* A request's Via lines, kept for our responses to it. If they don't fit,
 * at least the top one (the next hop back). */
static void save_vias(char *out, size_t outsz, const char *msg, const struct sockaddr_in *src)
{
    char ip[16];
    inet_ntoa_r(src->sin_addr, ip, sizeof(ip));
    if (sip_response_vias(msg, ip, ntohs(src->sin_port), out, outsz)) return;
    char top[256];
    get_header(msg, "Via", "v", top, sizeof(top));
    snprintf(out, outsz, "Via: %s\r\n", top);
    ESP_LOGW(TAG, "too many Via headers to keep -- answering with the first only");
}

/* Response to an inbound request, echoing its Via/From/To/Call-ID/CSeq, built
 * into buf. Returns its length, or 0 if it didn't fit. */
static int build_response(line_t *L, int code, const char *reason, const char *method,
                          bool with_sdp, int line, char *buf, size_t bufsz)
{
    char sdp[400] = "";
    int slen = 0;
    char extra[240] = "";
    size_t xl = 0;
    if (with_sdp) {
        slen = sdp_build(sdp, sizeof(sdp), L->sdp_id, L->sdp_ver, s_myip, rtp_local_port(line),
                         L->sdp_ev_pt, L->sdp_dir);
        xl += snprintf(extra + xl, sizeof(extra) - xl, "Content-Type: application/sdp\r\n");
    }
    /* A 2xx to an INVITE or UPDATE refreshes the dialog's target. */
    if (with_sdp || (code >= 200 && code < 300 && !strcmp(method, "UPDATE")))
        xl += snprintf(extra + xl, sizeof(extra) - xl,
                       "Contact: <sip:%s@%s:%d>\r\n", my_user(L), s_myip, SIP_PORT);
    /* Every final response says what we take, so a 405 is useful and the
     * server knows UPDATE works without SDP (RFC 3261 20.5). */
    if (code >= 200 && xl < sizeof(extra)) snprintf(extra + xl, sizeof(extra) - xl, "%s", ALLOW_HDR);
    int n = snprintf(buf, bufsz,
        "SIP/2.0 %d %s\r\n"
        "%s"
        "%s"
        "From: %s\r\n"
        "To: %s\r\n"
        "Call-ID: %s\r\n"
        "CSeq: %u %s\r\n"
        "%s"
        "Content-Length: %d\r\n\r\n%s",
        code, reason, L->in_via,
        /* Responses that set up the dialog carry its Record-Route back (12.1.1). */
        (!strcmp(method, "INVITE") && code > 100 && code < 300) ? L->in_rr : "",
        L->in_from, L->in_to, L->call_id, (unsigned)L->in_cseq, method,
        extra, slen, sdp);
    return (n > 0 && n < (int)bufsz) ? n : 0;
}

static void send_response(line_t *L, int code, const char *reason, const char *method,
                          bool with_sdp, int line)
{
    char *buf = s_tx;   /* static: see s_tx */
    if (build_response(L, code, reason, method, with_sdp, line, buf, MSG_MAX))
        udp_send(buf, &L->reply_addr);
}

/* A final response to the INVITE (or re-INVITE) L last received, resent until
 * its ACK arrives: see ist_t. */
static void ist_send_final(int line, line_t *L, int code, const char *reason, bool with_sdp)
{
    ist_t *t = &s_ist[line];
    t->call_id[0] = '\0';
    t->retx = false;
    keep_free(&t->msg);
    char *buf = malloc(MSG_MAX);
    if (!buf) { ESP_LOGE(TAG, "line %d: no memory for our %d response", line, code); return; }
    bool ok = build_response(L, code, reason, "INVITE", with_sdp, line, buf, MSG_MAX);
    if (ok) {
        udp_send(buf, &L->reply_addr);
        keep_msg(&t->msg, buf);
    }
    free(buf);
    if (!ok || !t->msg) return;
    int64_t now = esp_timer_get_time();
    strlcpy(t->call_id, L->call_id, sizeof(t->call_id));
    t->cseq = L->in_cseq;
    t->to = L->reply_addr;
    t->is_2xx = code >= 200 && code < 300;
    t->retx = true;
    t->interval_ms = T1_MS;
    t->next_us = now + (int64_t)T1_MS * 1000;
    t->until_us = now + (int64_t)TXN_MS * 1000;
}

/* The ACK for one of our final responses: stop resending it. */
static bool ist_ack(const char *callid, uint32_t cseq)
{
    for (int i = 0; i < NLINES; i++) {
        ist_t *t = &s_ist[i];
        if (!t->call_id[0] || t->cseq != cseq || strcmp(t->call_id, callid) != 0) continue;
        t->retx = false;
        return true;
    }
    return false;
}

/* A resent INVITE we've already given a final response: the same response
 * again. True if it was one. */
static bool ist_resend(const char *callid, uint32_t cseq)
{
    for (int i = 0; i < NLINES; i++) {
        ist_t *t = &s_ist[i];
        if (!t->call_id[0] || t->cseq != cseq || strcmp(t->call_id, callid) != 0) continue;
        udp_send(t->msg, &t->to);
        ESP_LOGI(TAG, "line %d: INVITE repeated -- sent our answer to it again", i);
        return true;
    }
    return false;
}

/* A response built from the request's own headers, leaving the line's saved
 * ones alone: for a request with no call behind it (busy, no such call,
 * refused), or one inside a call that needs only an answer (INFO, NOTIFY,
 * UPDATE). owner, if given, is the call's line, for our Contact and SDP. A
 * To without a tag gets one made from the Call-ID, the same on every resend
 * (RFC 3261 8.2.6.2). */
static void respond_stateless(const char *msg, const struct sockaddr_in *src, const char *callid,
                              int code, const char *reason, const char *method, int line,
                              const line_t *owner, bool with_sdp)
{
    /* Too big for the stack, and rare enough not to keep in RAM for good. */
    line_t *t = calloc(1, sizeof(*t));
    if (!t) { ESP_LOGE(TAG, "no memory to answer %s with %d", method, code); return; }
    if (owner) {
        t->local_call = owner->local_call;
        t->sdp_id = owner->sdp_id;
        t->sdp_ver = owner->sdp_ver;
        t->sdp_ev_pt = owner->sdp_ev_pt;
        t->sdp_dir = owner->sdp_dir;
        strlcpy(t->user, owner->user, sizeof(t->user));
        strlcpy(t->home, owner->home, sizeof(t->home));
    }
    save_vias(t->in_via, sizeof(t->in_via), msg, src);
    get_header(msg, "From", "f", t->in_from, sizeof(t->in_from));
    get_header(msg, "To", "t", t->in_to, sizeof(t->in_to));
    char tag[8];
    get_tag(t->in_to, tag, sizeof(tag));
    if (!tag[0] && code > 100) {
        uint32_t h = 2166136261u;   /* FNV-1a */
        for (const char *p = callid; *p; p++) { h ^= (uint8_t)*p; h *= 16777619u; }
        size_t n = strlen(t->in_to);
        snprintf(t->in_to + n, sizeof(t->in_to) - n, ";tag=%08x", (unsigned)h);
    }
    char cseq[64]; get_header(msg, "CSeq", NULL, cseq, sizeof(cseq)); t->in_cseq = atoi(cseq);
    strncpy(t->call_id, callid, sizeof(t->call_id) - 1);
    t->reply_addr = *src;
    send_response(t, code, reason, method, owner && with_sdp, line);
    free(t);
}

static void zombie_arm(int line)
{
    line_t *L = &s_l[line];
    zombie_t *z = &s_zombie[line];
    strlcpy(z->call_id, L->call_id, sizeof(z->call_id));
    strlcpy(z->from_tag, L->from_tag, sizeof(z->from_tag));
    snprintf(z->from_uri, sizeof(z->from_uri), "sip:%s@%s", my_user(L), my_host(L));
    strlcpy(z->branch, L->branch, sizeof(z->branch));
    strlcpy(z->dial_uri, L->dial_uri, sizeof(z->dial_uri));
    z->dest = L->dest;
    z->cseq = L->cseq;
    z->bye_sent = false;
    z->until_us = esp_timer_get_time() + (int64_t)ZOMBIE_MS * 1000;
}

/* A response to a given-up INVITE (see zombie_t). True if it was one. */
static bool zombie_response(const char *msg, const char *callid, uint32_t cseq, int code)
{
    int64_t now = esp_timer_get_time();
    for (int i = 0; i < NLINES; i++) {
        zombie_t *z = &s_zombie[i];
        if (!z->until_us || now >= z->until_us || z->cseq != cseq || strcmp(z->call_id, callid) != 0) continue;
        if (code < 200) return true;
        char to[224], contact[160], target[128], branch[40], buf[MSG_MAX];
        char rset[512], ruri[160], route[600] = "";
        get_header(msg, "To", "t", to, sizeof(to));
        bool ok = code < 300;
        target[0] = '\0';
        if (ok && get_header(msg, "Contact", "m", contact, sizeof(contact)))
            get_uri(contact, target, sizeof(target));
        if (!target[0]) strlcpy(target, z->dial_uri, sizeof(target));
        if (ok && sip_route_set(msg, true, rset, sizeof(rset)))
            sip_route_request(rset, target, ruri, sizeof(ruri), route, sizeof(route));
        else
            strlcpy(ruri, ok ? target : z->dial_uri, sizeof(ruri));
        /* ACK: a new transaction for a 2xx, the INVITE's own branch otherwise. */
        if (ok) rand_hex(branch, sizeof(branch)); else strlcpy(branch, z->branch, sizeof(branch));
        int n = snprintf(buf, sizeof(buf),
            "ACK %s SIP/2.0\r\n"
            "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%s;rport\r\n"
            "Max-Forwards: 70\r\n"
            "%s"
            "From: <%s>;tag=%s\r\n"
            "To: %s\r\n"
            "Call-ID: %s\r\n"
            "CSeq: %u ACK\r\n"
            "Content-Length: 0\r\n\r\n",
            ruri, s_myip, SIP_PORT, branch, route,
            z->from_uri, z->from_tag, to, z->call_id, (unsigned)z->cseq);
        if (n > 0 && n < (int)sizeof(buf)) udp_send(buf, &z->dest);
        if (ok && !z->bye_sent) {
            z->bye_sent = true;
            rand_hex(branch, sizeof(branch));
            n = snprintf(buf, sizeof(buf),
                "BYE %s SIP/2.0\r\n"
                "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%s;rport\r\n"
                "Max-Forwards: 70\r\n"
                "%s"
                "From: <%s>;tag=%s\r\n"
                "To: %s\r\n"
                "Call-ID: %s\r\n"
                "CSeq: %u BYE\r\n"
                "Content-Length: 0\r\n\r\n",
                ruri, s_myip, SIP_PORT, branch, route,
                z->from_uri, z->from_tag, to, z->call_id, (unsigned)(z->cseq + 1));
            if (n > 0 && n < (int)sizeof(buf)) {
                udp_send(buf, &z->dest);
                retx_arm(i, buf, &z->dest, z->call_id, "BYE");
            }
            ESP_LOGW(TAG, "line %d: answer (%d) arrived after we gave up on the call -- ACK, then BYE",
                     i, code);
        }
        return true;
    }
    return false;
}

/* ---------- inbound handling ---------- */

static int line_for_user(const char *user)
{
    for (int i = 0; i < NLINES; i++)
        if (s_l[i].enabled && strcmp(s_l[i].user, user) == 0) return i;
    return -1;
}

static int line_for_home(const char *number)
{
    for (int i = 0; i < NLINES; i++)
        if (s_l[i].home[0] && strcmp(s_l[i].home, number) == 0) return i;
    return -1;
}

static int line_for_callid(const char *callid)
{
    for (int i = 0; i < NLINES; i++)
        if (s_l[i].state != CALL_IDLE && strcmp(s_l[i].call_id, callid) == 0) return i;
    return -1;
}

static void reset_call(line_t *L)
{
    L->state = CALL_IDLE;
    L->to_tag[0] = L->remote_target[0] = L->remote_uri[0] = L->remote_name[0] = 0;
    L->peer_rtp_ip[0] = 0; L->peer_rtp_port = 0;
    L->call_auth_tries = 0;
    L->local_call = false;
    L->hotline = false;
    L->invite_deadline_us = 0;
    L->sdp_id = 0;
    L->rang = L->early_media = L->offer_pending = false;
    L->route[0] = L->in_rr[0] = '\0';
    /* Nothing more to resend for this call. A final non-2xx (603, 487) keeps
     * going until its ACK: it was sent just before the call ended here. */
    int line = (int)(L - s_l);
    s_inv[line].active = false;
    if (s_ist[line].is_2xx && strcmp(s_ist[line].call_id, L->call_id) == 0) s_ist[line].retx = false;
}

/* Removing a registration when its account changes or VoIP is turned off
 * (REGISTER with Expires: 0), so the server stops sending the old number's
 * calls here. Kept apart from the line, whose account has already changed:
 * the old one's name, password, server and challenge are copied here. If it
 * gets lost, the binding still lapses within REG_EXPIRES. */
typedef struct {
    bool     active;
    bool     due;         /* not sent yet: the SIP task sends it (callers may be short of stack) */
    char     user[32], pass[48], server[64], call_id[40], tag[24];
    uint32_t cseq;
    uint8_t  tries;
    struct sockaddr_in to;
    digest_t dg;
    int64_t  until_us;
} unreg_t;
static unreg_t s_unreg[NLINES];

static void unreg_send(int i)
{
    unreg_t *u = &s_unreg[i];
    u->cseq++;
    char ah[768] = "";
    if (u->dg.ch.nonce[0]) {
        char uri[80];
        snprintf(uri, sizeof(uri), "sip:%s", u->server);
        digest_header(&u->dg, u->user, u->pass, "REGISTER", uri, ah, sizeof(ah));
    }
    register_send(u->server, &u->to, u->user, u->tag, u->call_id, u->cseq, 0, ah);
    retx_arm(NLINES + i, s_tx, &u->to, u->call_id, "REGISTER");   /* register_send() built it in s_tx */
}

/* Unregisters line's current binding, if it has one, and starts the line
 * afresh: a new Call-ID and no challenge, as for a new account. */
static void unreg_start(int line)
{
    line_t *L = &s_l[line];
    if (L->registered && L->user[0] && s_server_ip[0]) {
        unreg_t *u = &s_unreg[line];
        strlcpy(u->user, L->user, sizeof(u->user));
        strlcpy(u->pass, L->pass, sizeof(u->pass));
        strlcpy(u->server, s_server, sizeof(u->server));
        strlcpy(u->call_id, L->reg_call_id, sizeof(u->call_id));
        strlcpy(u->tag, L->reg_tag, sizeof(u->tag));
        u->cseq = L->reg_cseq;
        u->tries = 0;
        u->to = s_server_addr;
        u->dg = s_reg_dg[line];
        u->until_us = esp_timer_get_time() + (int64_t)TXN_MS * 1000;
        u->active = true;
        u->due = true;
        ESP_LOGI(TAG, "line %d: unregistering '%s' from %s", line, u->user, u->server);
    }
    L->registered = false;
    L->reg_refresh_at_us = 0;
    L->reg_auth_tries = 0;
    L->reg_fails = 0;
    L->reg_expires = REG_EXPIRES;
    L->reg_call_id[0] = L->reg_tag[0] = '\0';
    s_reg_dg[line].ch.nonce[0] = '\0';
}

/* A response to one of our unregisters. True if it was one. */
static bool unreg_response(const char *msg, const char *callid, uint32_t cseq, int code)
{
    for (int i = 0; i < NLINES; i++) {
        unreg_t *u = &s_unreg[i];
        if (!u->active || strcmp(u->call_id, callid) != 0) continue;
        if (cseq != u->cseq || code < 200) return true;
        retx_answered(callid, "REGISTER");
        bool stale;
        if ((code == 401 || code == 407) && u->tries < 2 &&
            digest_take(&u->dg, msg, code, &stale, i, "unregister")) {
            u->tries++;
            unreg_send(i);
            return true;
        }
        if (code < 300) ESP_LOGI(TAG, "line %d: '%s' unregistered", i, u->user);
        else ESP_LOGW(TAG, "line %d: unregistering '%s' failed (%d); it lapses by itself", i, u->user, code);
        u->active = false;
        return true;
    }
    return false;
}

/* A REGISTER that failed: try again later, sooner for the first failures
 * and never sooner than min_wait_s or the server's Retry-After. */
static void reg_failed(int line, int code, const char *why, int min_wait_s, const char *msg)
{
    line_t *L = &s_l[line];
    L->registered = false;
    if (L->reg_fails < 255) L->reg_fails++;
    int wait = REG_RETRY_S;
    for (int k = 1; k < L->reg_fails && wait < REG_MAX_BACKOFF_S; k++) wait *= 2;
    if (wait > REG_MAX_BACKOFF_S) wait = REG_MAX_BACKOFF_S;
    if (wait < min_wait_s) wait = min_wait_s;
    char ra[16];
    if (get_header(msg, "Retry-After", NULL, ra, sizeof(ra))) {
        int r = atoi(ra);
        if (r > 3600) r = 3600;
        if (r > wait) wait = r;
    }
    L->reg_refresh_at_us = esp_timer_get_time() + (int64_t)wait * 1000000;
    emit(line, VOIP_EV_REGISTER_FAILED, NULL);
    ESP_LOGW(TAG, "line %d: REGISTER failed (%d)%s%s -- trying again in %d s", line, code,
             why ? ": " : "", why ? why : "", wait);
}

static void handle_response(const char *msg, const struct sockaddr_in *src)
{
    if (strlen(msg) < 12) return; /* "SIP/2.0 NNN " at least */
    int code = atoi(msg + 8); /* after "SIP/2.0 " */
    char callid[80], cseq[64];
    if (!get_header(msg, "Call-ID", "i", callid, sizeof(callid))) return;
    get_header(msg, "CSeq", NULL, cseq, sizeof(cseq));
    uint32_t cseq_num = (uint32_t)strtoul(cseq, NULL, 10);
    bool is_reg = strstr(cseq, "REGISTER") != NULL;
    bool is_inv = strstr(cseq, "INVITE") != NULL;
    if (strstr(cseq, "BYE"))    { if (code >= 200) retx_answered(callid, "BYE");    return; }
    if (strstr(cseq, "CANCEL")) { if (code >= 200) retx_answered(callid, "CANCEL"); return; }
    if (is_inv && code >= 200 && code < 300 && ack_resend(callid, cseq_num)) return;
    if (is_inv && zombie_response(msg, callid, cseq_num, code)) return;

    if (is_reg && unreg_response(msg, callid, cseq_num, code)) return;

    int line = -1;
    for (int i = 0; i < NLINES; i++)
        if (!strcmp(is_reg ? s_l[i].reg_call_id : s_l[i].call_id, callid)) { line = i; break; }
    if (line < 0) return;
    line_t *L = &s_l[line];

    if (is_reg) {
        /* Only the answer to our latest REGISTER: a late one for an earlier
         * try (a resend, or the challenge before the authenticated retry)
         * would otherwise count as a second 401 and look like a bad password. */
        if (cseq_num != L->reg_cseq) return;
        if (code < 200) return;
        if (code == 401 || code == 407) {
            /* Answer a fresh challenge once, and a stale nonce (refreshes
             * reuse the last one) a few times. Another 401 to a fresh answer
             * means the password is wrong: back off hard, since retrying bad
             * credentials every few seconds was seen to starve the board's
             * Wi-Fi badly enough to hang the web UI. */
            bool stale = false;
            bool ok = digest_take(&s_reg_dg[line], msg, code, &stale, line, "REGISTER");
            if (ok && (L->reg_auth_tries == 0 || (stale && L->reg_auth_tries < 3))) {
                L->reg_auth_tries++;
                send_register(line, true, REG_AUTH_RETRY_SAFETY_S);
                return;
            }
            reg_failed(line, code, ok ? "wrong SIP password? set it with 'sip_set'"
                                      : "the server's challenge can't be answered",
                       REG_FAIL_BACKOFF_S, msg);
        } else if (code >= 200 && code < 300) {
            char ours[96];
            snprintf(ours, sizeof(ours), "sip:%s@%s:%d", L->user, s_myip, SIP_PORT);
            int granted = sip_granted_expires(msg, ours, L->reg_expires);
            if (granted <= 0) {
                reg_failed(line, code, "the server granted no registration time", 0, msg);
                return;
            }
            bool refresh_only = L->registered;   /* logged at debug level: it repeats every minute or so */
            if (!L->registered) { L->registered = true; emit(line, VOIP_EV_REGISTERED, NULL); }
            /* Refresh at half the time, and no later than half what we asked
             * for: a server granting more mustn't let a NAT forget us. */
            int eff = granted < L->reg_expires ? granted : L->reg_expires;
            int refresh = eff / 2 < 5 ? 5 : eff / 2;
            L->reg_refresh_at_us = esp_timer_get_time() + (int64_t)refresh * 1000000;
            L->reg_auth_tries = 0;
            L->reg_fails = 0;
            esp_log_level_t lv = refresh_only ? ESP_LOG_DEBUG : ESP_LOG_INFO;
            if (granted != L->reg_expires)
                ESP_LOG_LEVEL_LOCAL(lv, TAG, "line %d: registered as '%s' @ %s for %d s (asked %d)", line, L->user,
                                    s_server, granted, L->reg_expires);
            else
                ESP_LOG_LEVEL_LOCAL(lv, TAG, "line %d: registered as '%s' @ %s", line, L->user, s_server);
        } else if (code == 423) {
            /* Interval Too Brief: ask again for at least Min-Expires. */
            char me[16];
            get_header(msg, "Min-Expires", NULL, me, sizeof(me));
            int m = atoi(me);
            if (m > L->reg_expires && m <= 7200) {
                ESP_LOGI(TAG, "line %d: the server wants registrations of at least %d s", line, m);
                L->reg_expires = m;
                send_register(line, true, REG_RETRY_S);
                return;
            }
            reg_failed(line, code, "no usable Min-Expires", 0, msg);
        } else {
            /* 403 Forbidden or 404 Not Found won't change soon: no point
             * asking every few seconds. */
            reg_failed(line, code, code == 403 ? "forbidden -- is the account set up on the server?" :
                                   code == 404 ? "the server doesn't know this user" : NULL,
                       (code == 403 || code == 404) ? REG_FAIL_BACKOFF_S : 0, msg);
        }
        return;
    }

    if (is_inv && L->state == CALL_OUTGOING) {
        /* Only for our current INVITE: a late answer to the one before the
         * authenticated retry (a repeated 401, say) belongs to nothing now. */
        if (cseq_num != L->cseq) return;
        /* Any response at all means the INVITE got there: stop resending it.
         * An ordinary call may now ring as long as it likes. The hotline keeps
         * its short deadline. */
        s_inv[line].active = false;
        if (!L->hotline) L->invite_deadline_us = 0;
        if (code == 401 || code == 407) {
            /* Every final response to an INVITE is ACKed, the one we give
             * up on too (same branch). */
            char to[160];
            get_header(msg, "To", "t", to, sizeof(to)); get_tag(to, L->to_tag, sizeof(L->to_tag));
            send_ack(line, false);
            digest_t d;
            bool stale = false;
            bool ok = digest_take(&d, msg, code, &stale, line, "INVITE");
            if (!ok || L->call_auth_tries >= 3 || (L->call_auth_tries > 0 && !stale)) {
                L->last_result = code;
                reset_call(L);
                emit(line, VOIP_EV_CLOSED, NULL);
                return;
            }
            char auth[768];
            digest_header(&d, L->user, L->pass, "INVITE", L->dial_uri, auth, sizeof(auth));
            L->call_auth_tries++;
            rand_hex(L->branch, sizeof(L->branch));
            L->to_tag[0] = 0;
            if (!L->hotline)
                L->invite_deadline_us = esp_timer_get_time() + (int64_t)INVITE_NORESP_MS * 1000;
            send_invite(line, auth);
        } else if (code >= 200 && code < 300) {
            char to[160], contact[160];
            get_header(msg, "To", "t", to, sizeof(to)); get_tag(to, L->to_tag, sizeof(L->to_tag));
            if (get_header(msg, "Contact", "m", contact, sizeof(contact)))
                get_uri(contact, L->remote_target, sizeof(L->remote_target));
            /* The route set, from our end outward (12.1.2). */
            if (!sip_route_set(msg, true, L->route, sizeof(L->route)))
                ESP_LOGW(TAG, "line %d: Record-Route too long to keep -- in-call requests go direct", line);
            char sip_[16];
            uint16_t sport_ = 0;
            bool has_sdp = parse_sdp(msg, sip_, sizeof(sip_), &sport_);
            if (has_sdp) {
                strlcpy(L->peer_rtp_ip, sip_, sizeof(L->peer_rtp_ip));
                L->peer_rtp_port = sport_;
            }
            send_ack(line, true); /* 2xx ACK: new transaction to peer target */
            L->invite_deadline_us = 0;
            /* Dialed digits go to the far end as the telephone-event it offered. */
            if (has_sdp) rtp_set_event_pt(line, sdp_event_pt(msg));
            /* After early media the 2xx may repeat the 183's answer or carry
             * none: the media already running is the call's. */
            bool pcmu = has_sdp ? sdp_offers_pcmu(msg) : L->early_media;
            if (!pcmu) ESP_LOGW(TAG, "line %d: the answer has no PCMU -- ending the call", line);
            bool media = pcmu && L->peer_rtp_port;
            if (media && L->early_media) rtp_set_remote(line, L->peer_rtp_ip, L->peer_rtp_port);
            else if (media) media = rtp_start(line, L->peer_rtp_ip, L->peer_rtp_port) == ESP_OK;
            if (media) {
                /* An answer that holds us from the start (rare) is followed too. */
                rtp_apply_direction(line, sdp_answer_direction(sdp_direction(msg)));
                L->state = CALL_ACTIVE;
                L->last_result = code;
                emit(line, VOIP_EV_ANSWERED, NULL);
            } else {
                if (L->early_media) rtp_stop(line);
                send_bye(line);
                L->last_result = VOIP_RESULT_NO_MEDIA;
                reset_call(L);
                emit(line, VOIP_EV_CLOSED, NULL);
            }
        } else if (code >= 180 && code < 200) {
            /* 180 Ringing or 183 Session Progress. With an SDP (183, and
             * Asterisk's progressinband 180), the far end's own ringback,
             * busy tone or announcement: play it. Without, ring locally. The
             * dial-tone hotline is answered at once and plays its own tone. */
            char ip[16];
            uint16_t port = 0;
            if (!L->hotline && !L->early_media && parse_sdp(msg, ip, sizeof(ip), &port) &&
                sdp_offers_pcmu(msg)) {
                strlcpy(L->peer_rtp_ip, ip, sizeof(L->peer_rtp_ip));
                L->peer_rtp_port = port;
                rtp_set_event_pt(line, sdp_event_pt(msg));
                if (rtp_start(line, ip, port) == ESP_OK) {
                    rtp_set_direction(line, false, true);   /* listen only until answered */
                    rtp_set_quiet(line, true);              /* but send silence, so NAT lets the audio in */
                    L->early_media = true;
                    ESP_LOGI(TAG, "line %d: early media (%d) from %s:%u", line, code, ip, port);
                    emit(line, VOIP_EV_EARLY_MEDIA, NULL);
                }
            }
            if (!L->rang && !L->early_media) {
                L->rang = true;
                emit(line, VOIP_EV_RINGING, NULL);
            }
        } else if (code >= 300) {
            char to[160];
            get_header(msg, "To", "t", to, sizeof(to)); get_tag(to, L->to_tag, sizeof(L->to_tag));
            send_ack(line, false); /* ACK the non-2xx final (same branch) */
            if (L->early_media) rtp_stop(line);
            L->last_result = code;
            L->last_cause = sip_q850_cause(msg);
            reset_call(L);
            emit(line, VOIP_EV_CLOSED, NULL);
            ESP_LOGW(TAG, "line %d: INVITE failed %d (Q.850 cause %d)", line, code, L->last_cause);
        }
    }
    /* 100 Trying and BYE/CANCEL responses: nothing to do. */
}

/* Calls only come through the configured SIP server. Anything else on the
 * network (or, once registered through a router to a server on the
 * internet, a SIP scanner) could otherwise ring the phone or hang up a
 * call. */
static bool from_server(const struct sockaddr_in *src)
{
    if (!s_server_ip[0]) return false;
    return src->sin_addr.s_addr == s_server_addr.sin_addr.s_addr;
}

/* Same IPv4 subnet as our own station address: another board at home. */
static bool on_our_network(const struct sockaddr_in *src)
{
    esp_netif_ip_info_t ii;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta || esp_netif_get_ip_info(sta, &ii) != ESP_OK || !ii.ip.addr) return false;
    return (src->sin_addr.s_addr & ii.netmask.addr) == (ii.ip.addr & ii.netmask.addr);
}

static void request_user(const char *msg, char *out, size_t outsz)
{
    out[0] = '\0';
    const char *u = strchr(msg, ':');   /* "INVITE sip:USER@host ..." */
    if (!u) return;
    u++;
    size_t i = 0;
    while (u[i] && u[i] != '@' && u[i] != ' ' && i < outsz - 1) { out[i] = u[i]; i++; }
    out[i] = '\0';
}

/* A home-network request: a new INVITE to one of our home numbers, or a
 * request inside a home-network call, from that call's peer. Only from this
 * subnet -- the same trust as the rest of the web UI. */
static bool from_home_peer(const char *method, const char *msg, const char *callid,
                           const struct sockaddr_in *src)
{
    if (!on_our_network(src)) return false;
    int line = line_for_callid(callid);
    if (line >= 0) {
        /* A late BYE/CANCEL/ACK for a call that has already ended here gets a
         * plain answer below rather than being ignored (and resent at us). */
        if (s_l[line].state == CALL_IDLE) return strcmp(method, "INVITE") != 0;
        return s_l[line].local_call && s_l[line].dest.sin_addr.s_addr == src->sin_addr.s_addr;
    }
    if (strcmp(method, "INVITE") != 0) return false;
    char user[40];
    request_user(msg, user, sizeof(user));
    return line_for_home(user) >= 0;
}

/* A new offer inside a call (re-INVITE or UPDATE): take its address,
 * telephone-event number and direction, and bump our SDP's version if our
 * answer changes. False if it has no PCMU: then the caller answers 488 and
 * the call carries on as it was (RFC 3261 14.2). */
static bool apply_offer(int line, line_t *L, const char *msg)
{
    if (!sdp_offers_pcmu(msg)) return false;
    char ip[16];
    uint16_t port = 0;
    bool moved = false;
    if (parse_sdp(msg, ip, sizeof(ip), &port) && strcmp(ip, "0.0.0.0") != 0 &&
        (strcmp(ip, L->peer_rtp_ip) != 0 || port != L->peer_rtp_port)) {
        strlcpy(L->peer_rtp_ip, ip, sizeof(L->peer_rtp_ip));
        L->peer_rtp_port = port;
        moved = true;
    }
    int ev = sdp_event_pt(msg);
    sdp_dir_t dir = sdp_answer_direction(sdp_direction(msg));
    if (ev != L->sdp_ev_pt || dir != L->sdp_dir) {
        L->sdp_ev_pt = ev;
        L->sdp_dir = dir;
        L->sdp_ver++;
    }
    L->peer_event_pt = ev;
    if (L->state == CALL_ACTIVE) {
        if (moved) rtp_set_remote(line, L->peer_rtp_ip, L->peer_rtp_port);
        rtp_set_event_pt(line, ev);
        rtp_apply_direction(line, dir);
    }
    ESP_LOGI(TAG, "line %d: new offer -- %s:%u, %s, telephone-event %d", line,
             L->peer_rtp_ip, L->peer_rtp_port, sdp_dir_name(dir), ev);
    return true;
}

/* The ACK to our 200 that offered SDP (a re-INVITE without one): it carries
 * the far end's answer. Follow its address, telephone-event number and
 * direction; our own SDP, the offer, stays as it was. */
static void ack_answer(int line, const char *msg)
{
    line_t *L = &s_l[line];
    L->offer_pending = false;
    char ip[16];
    uint16_t port = 0;
    if (!parse_sdp(msg, ip, sizeof(ip), &port)) {
        ESP_LOGW(TAG, "line %d: the ACK has no answer to our offer -- media stays as it was", line);
        return;
    }
    if (!sdp_offers_pcmu(msg)) {
        ESP_LOGW(TAG, "line %d: the ACK's answer has no PCMU -- media stays as it was", line);
        return;
    }
    if (L->state != CALL_ACTIVE) return;
    if (strcmp(ip, "0.0.0.0") != 0 && (strcmp(ip, L->peer_rtp_ip) != 0 || port != L->peer_rtp_port)) {
        strlcpy(L->peer_rtp_ip, ip, sizeof(L->peer_rtp_ip));
        L->peer_rtp_port = port;
        rtp_set_remote(line, ip, port);
    }
    L->peer_event_pt = sdp_event_pt(msg);
    rtp_set_event_pt(line, L->peer_event_pt);
    rtp_apply_direction(line, sdp_answer_direction(sdp_direction(msg)));
    ESP_LOGI(TAG, "line %d: answer in the ACK -- %s:%u", line, L->peer_rtp_ip, L->peer_rtp_port);
}

/* Any request other than INVITE, ACK, OPTIONS, or a BYE or CANCEL for a call
 * we have: answered from its own headers, so the line's saved INVITE headers
 * (which our 200 OK and resends are built from) stay as they are. line is the
 * call it belongs to, or -1. Left unanswered, each would be resent for 32 s,
 * and an unanswered UPDATE session refresh can end the call. */
static void answer_other(const char *msg, const struct sockaddr_in *src, const char *callid,
                         const char *method, int line)
{
    line_t *L = line >= 0 ? &s_l[line] : NULL;
    int at = line >= 0 ? line : 0;
    if (!strcmp(method, "BYE") || !strcmp(method, "CANCEL")) {
        /* For a call that has already ended here: answer, so it isn't resent. */
        respond_stateless(msg, src, callid, 481, "Call Does Not Exist", method, at, NULL, false);
    } else if (!strcmp(method, "INFO")) {
        /* Mid-call INFO (SIP INFO DTMF, keep-alives): nothing to do with it. */
        if (L) respond_stateless(msg, src, callid, 200, "OK", method, at, L, false);
        else   respond_stateless(msg, src, callid, 481, "Call Does Not Exist", method, at, NULL, false);
    } else if (!strcmp(method, "UPDATE")) {
        /* A session refresh, or Asterisk's connected-line update. An offer
         * is applied (new address, hold) and answered, as for a re-INVITE. */
        char ip[16];
        uint16_t port = 0;
        bool offer = parse_sdp(msg, ip, sizeof(ip), &port);
        if (!L) {
            respond_stateless(msg, src, callid, 481, "Call Does Not Exist", method, at, NULL, false);
        } else if (offer && !apply_offer(line, L, msg)) {
            respond_stateless(msg, src, callid, 488, "Not Acceptable Here", method, at, NULL, false);
            ESP_LOGW(TAG, "line %d: UPDATE refused (488): its offer has no PCMU", line);
        } else {
            respond_stateless(msg, src, callid, 200, "OK", method, at, L, offer);
            ESP_LOGI(TAG, "line %d: UPDATE%s answered", line, offer ? " with SDP," : "");
        }
    } else if (!strcmp(method, "NOTIFY")) {
        /* We subscribe to nothing, but Asterisk sends voicemail-waiting
         * NOTIFYs unasked (message-summary): take those, refuse others. */
        char ev[40];
        get_header(msg, "Event", "o", ev, sizeof(ev));
        if (L || !strncasecmp(ev, "message-summary", 15))
            respond_stateless(msg, src, callid, 200, "OK", method, at, L, false);
        else
            respond_stateless(msg, src, callid, 481, "Subscription Does Not Exist", method, at, NULL, false);
    } else if (!strcmp(method, "REFER") || !strcmp(method, "MESSAGE") || !strcmp(method, "SUBSCRIBE") ||
               !strcmp(method, "PUBLISH") || !strcmp(method, "PRACK")) {
        respond_stateless(msg, src, callid, 405, "Method Not Allowed", method, at, L, false);
        ESP_LOGI(TAG, "%s refused (405)", method);
    } else {
        respond_stateless(msg, src, callid, 501, "Not Implemented", method, at, L, false);
        ESP_LOGI(TAG, "%s refused (501)", method);
    }
}

static void handle_request(const char *msg, const struct sockaddr_in *src)
{
    char method[16] = "";
    sscanf(msg, "%15s", method);
    char callid[80];
    if (!get_header(msg, "Call-ID", "i", callid, sizeof(callid))) return;
    char cseqh[64];
    get_header(msg, "CSeq", NULL, cseqh, sizeof(cseqh));
    uint32_t cseq_num = (uint32_t)strtoul(cseqh, NULL, 10);

    /* Our own INVITE transactions first, whoever sent this: an ACK only stops
     * a resend, and a repeated INVITE only gets the answer it already had,
     * sent to where the first went. */
    if (!strcmp(method, "ACK")) {
        int al = line_for_callid(callid);
        if (al >= 0 && s_l[al].offer_pending && cseq_num == s_l[al].in_cseq) ack_answer(al, msg);
        if (ist_ack(callid, cseq_num)) return;
    }
    if (!strcmp(method, "INVITE") && ist_resend(callid, cseq_num)) return;

    bool home = !from_server(src) && from_home_peer(method, msg, callid, src);
    /* A BYE/CANCEL from a board on our network for a call we no longer have
     * (we hung up first, or both sides did at once): answer it so the peer
     * stops resending it for several seconds, instead of ignoring it. */
    if (!home && !from_server(src) && (!strcmp(method, "BYE") || !strcmp(method, "CANCEL")) &&
        on_our_network(src) && line_for_callid(callid) < 0) {
        respond_stateless(msg, src, callid, 481, "Call Does Not Exist", method, 0, NULL, false);
        return;
    }
    if (strcmp(method, "OPTIONS") != 0 && !from_server(src) && !home) {
        static int64_t s_last_warn_us;
        static bool s_warned;
        int64_t now = esp_timer_get_time();
        if (!s_warned || now - s_last_warn_us > 60 * 1000000LL) {
            s_warned = true;
            s_last_warn_us = now;
            ESP_LOGW(TAG, "ignoring %s from %s -- not the SIP server (%s)",
                     method, inet_ntoa(src->sin_addr), s_server_ip[0] ? s_server_ip : "unresolved");
        }
        return;
    }

    if (strcmp(method, "OPTIONS") == 0) {
        respond_stateless(msg, src, callid, 200, "OK", "OPTIONS", 0, NULL, false);
        return;
    }

    if (strcmp(method, "INVITE") == 0) {
        /* Re-INVITE (same Call-ID as an already-established call on one of
         * our lines) vs. a genuinely new call: MUST be checked before the
         * ruri_user/CALL_IDLE logic below, which has no way to tell "this
         * call is already ours, being renegotiated" from "someone else is
         * calling while I'm busy" -- both look like "line busy" to it, and
         * it used to answer a re-INVITE with 486 Busy Here into the very
         * dialog it was renegotiating. Asterisk commonly sends one of
         * these seconds after answer (its own default direct_media/
         * session-timer behavior); we don't support renegotiating, so just
         * re-confirm the SDP we already answered with -- same RTP port,
         * nothing actually changes -- which is the standard way a device
         * that can't renegotiate mid-call satisfies this without dropping
         * the call. */
        /* A repeat of an INVITE we've already answered was handled above
         * (ist_resend()); a call that has ended here matches no line. */
        int re_line = line_for_callid(callid);
        if (re_line >= 0) {
            line_t *L = &s_l[re_line];
            if (L->state == CALL_INCOMING && cseq_num == L->in_cseq) {
                /* The caller's INVITE again while we ring: our 180 was lost.
                 * Not a re-INVITE, so not answered. */
                send_response(L, 180, "Ringing", "INVITE", false, re_line);
                return;
            }
            if (L->state != CALL_ACTIVE) {
                /* A re-INVITE before the call is up: not now (RFC 3261 14.2). */
                respond_stateless(msg, src, callid, 491, "Request Pending", "INVITE", re_line, NULL, false);
                return;
            }
            save_vias(L->in_via, sizeof(L->in_via), msg, src);
            get_header(msg, "From", "f", L->in_from, sizeof(L->in_from));
            get_header(msg, "To", "t", L->in_to, sizeof(L->in_to));
            L->in_cseq = cseq_num;
            L->reply_addr = *src;
            char oip[16];
            uint16_t oport = 0;
            if (!parse_sdp(msg, oip, sizeof(oip), &oport)) {
                /* No offer: ours goes in the 200, unchanged; the answer
                 * comes in the ACK, and we keep the media as it is. */
                ist_send_final(re_line, L, 200, "OK", true);
                L->offer_pending = true;
                ESP_LOGI(TAG, "line %d: re-INVITE without SDP, offered ours unchanged", re_line);
            } else if (apply_offer(re_line, L, msg)) {
                ist_send_final(re_line, L, 200, "OK", true);
            } else {
                ist_send_final(re_line, L, 488, "Not Acceptable Here", false);
                ESP_LOGW(TAG, "line %d: re-INVITE refused (488): its offer has no PCMU; the call goes on", re_line);
            }
            return;
        }

        char ruri_user[40] = "", to[160], from[160];
        request_user(msg, ruri_user, sizeof(ruri_user));
        int line = home ? line_for_home(ruri_user) : line_for_user(ruri_user);
        if (line < 0) line = 0; /* best effort on single-account boxes */
        line_t *L = &s_l[line];

        if (L->state != CALL_IDLE) {
            respond_stateless(msg, src, callid, 486, "Busy Here", "INVITE", line, NULL, false);
            return;
        }
        /* Only ring for a call we can carry: an offer with an address and
         * PCMU. Without one (no SDP at all, or only other codecs) refuse it
         * now, instead of ringing the phone and answering a call that would
         * connect silent or not at all. */
        char sdp_ip[16];
        uint16_t sdp_port = 0;
        bool has_sdp = parse_sdp(msg, sdp_ip, sizeof(sdp_ip), &sdp_port);
        if (!has_sdp || !sdp_offers_pcmu(msg)) {
            respond_stateless(msg, src, callid, 488, "Not Acceptable Here", "INVITE", line, NULL, false);
            ESP_LOGW(TAG, "line %d: refused a call (488): %s", line,
                     has_sdp ? "its offer has no PCMU (G.711 u-law)" : "no usable SDP offer in the INVITE");
            return;
        }

        strncpy(L->call_id, callid, sizeof(L->call_id) - 1);
        L->local_call = home;
        L->dest = home ? *src : s_server_addr;
        save_vias(L->in_via, sizeof(L->in_via), msg, src);
        get_header(msg, "From", "f", L->in_from, sizeof(L->in_from));
        get_header(msg, "To", "t", to, sizeof(to));
        get_header(msg, "From", "f", from, sizeof(from));
        get_uri(from, L->remote_uri, sizeof(L->remote_uri));
        get_display_name(from, L->remote_name, sizeof(L->remote_name));
        char contact[160];
        if (get_header(msg, "Contact", "m", contact, sizeof(contact)))
            get_uri(contact, L->remote_target, sizeof(L->remote_target));
        get_tag(from, L->to_tag, sizeof(L->to_tag)); /* peer's tag (their From) */
        sip_copy_headers(msg, "Record-Route", NULL, L->in_rr, sizeof(L->in_rr));
        if (!sip_route_set(msg, false, L->route, sizeof(L->route)))
            ESP_LOGW(TAG, "line %d: Record-Route too long to keep -- in-call requests go direct", line);
        L->in_cseq = cseq_num;
        rand_hex(L->from_tag, sizeof(L->from_tag));   /* our tag */
        /* Build via a local temp: snprintf'ing L->in_to from L->from_tag (both
         * inside s_l) trips -Wrestrict. */
        char to_tagged[224];
        snprintf(to_tagged, sizeof(to_tagged), "%s;tag=%s", to, L->from_tag);
        strncpy(L->in_to, to_tagged, sizeof(L->in_to) - 1);
        L->in_to[sizeof(L->in_to) - 1] = '\0';
        parse_sdp(msg, L->peer_rtp_ip, sizeof(L->peer_rtp_ip), &L->peer_rtp_port);
        L->peer_event_pt = sdp_event_pt(msg);
        sdp_new_call(L, L->peer_event_pt, sdp_answer_direction(sdp_direction(msg)));
        L->reply_addr = *src;
        L->state = CALL_INCOMING;

        send_response(L, 100, "Trying", "INVITE", false, line);
        send_response(L, 180, "Ringing", "INVITE", false, line);
        emit(line, VOIP_EV_INCOMING, L->remote_uri);
        ESP_LOGI(TAG, "line %d: incoming call from %s%s%s%s", line,
                 L->remote_name[0] ? "\"" : "", L->remote_name,
                 L->remote_name[0] ? "\" " : "", L->remote_uri);
        return;
    }

    /* In-dialog request: match by Call-ID. */
    int line = line_for_callid(callid);
    if (!strcmp(method, "ACK")) return;   /* media already up from our 200 OK */
    if (line < 0 || (strcmp(method, "BYE") != 0 && strcmp(method, "CANCEL") != 0)) {
        answer_other(msg, src, callid, method, line);
        return;
    }
    line_t *L = &s_l[line];
    save_vias(L->in_via, sizeof(L->in_via), msg, src);
    get_header(msg, "From", "f", L->in_from, sizeof(L->in_from));
    /* A CANCEL's To is the INVITE's, without our tag: keep the tagged one, so
     * the 200 and the 487 carry the same tag as our 180 did. */
    if (strcmp(method, "CANCEL") != 0) get_header(msg, "To", "t", L->in_to, sizeof(L->in_to));
    L->in_cseq = cseq_num;
    L->reply_addr = *src;

    if (strcmp(method, "BYE") == 0) {
        send_response(L, 200, "OK", "BYE", false, line);
        rtp_stop(line);
        reset_call(L);
        emit(line, VOIP_EV_CLOSED, NULL);
        ESP_LOGI(TAG, "line %d: remote hung up (BYE)", line);
        return;
    }
    if (strcmp(method, "CANCEL") == 0) {
        send_response(L, 200, "OK", "CANCEL", false, line);
        /* Too late once we've answered (it crossed our 200 OK): the call
         * stands, and the caller ends it with a BYE (RFC 3261 9.2). */
        if (L->state != CALL_INCOMING) return;
        ist_send_final(line, L, 487, "Request Terminated", false);
        rtp_stop(line);
        reset_call(L);
        emit(line, VOIP_EV_CLOSED, NULL);
        return;
    }
}

/* ---------- server resolution + main task ---------- */

/* Shared by resolve_server() (the configured account's server, cached into
 * s_server_ip) and voip_probe_number() (an arbitrary candidate server/number
 * check that must NOT disturb that cached state -- it may be run before
 * VoIP is even configured, or against a different host entirely). */
static bool resolve_host(const char *host, char *ip_out, size_t ip_out_len, bool log_failure)
{
    if (!host || !ip_out || ip_out_len == 0) return false;
    struct in_addr a;
    if (inet_aton(host, &a)) { strncpy(ip_out, host, ip_out_len - 1); ip_out[ip_out_len - 1] = 0; return true; }

    size_t hl = strlen(host);
    if (hl > 6 && strcasecmp(host + hl - 6, ".local") == 0) {
        char base[64];
        size_t bl = hl - 6;
        if (bl >= sizeof(base)) bl = sizeof(base) - 1;
        memcpy(base, host, bl);
        base[bl] = '\0';
        esp_ip4_addr_t ip;
        if (mdns_query_a(base, 2000, &ip) == ESP_OK) {
            snprintf(ip_out, ip_out_len, IPSTR, IP2STR(&ip));
            return true;
        }
        if (log_failure) ESP_LOGW(TAG, "mDNS could not resolve %s", host);
        return false;
    }

    struct hostent *he = gethostbyname(host);
    if (he && he->h_addr_list[0]) {
        struct in_addr *ia = (struct in_addr *)he->h_addr_list[0];
        strncpy(ip_out, inet_ntoa(*ia), ip_out_len - 1); ip_out[ip_out_len - 1] = 0;
        return true;
    }
    if (log_failure) ESP_LOGW(TAG, "could not resolve host '%s'", host);
    return false;
}

/* The server is looked up by the background task until it's found, and then
 * again whenever the board's own address changes. `log_failure` is false for
 * repeat attempts: the caller says so once and then stays quiet. */
/* The server setting is "host" or "host:port" (port 5060 if left out). The
 * whole string goes into SIP URIs (sip:user@host:port is valid SIP); only the
 * lookup and the destination port need it split. The board's own SIP port
 * stays 5060 either way. */
static int split_host_port(const char *server, char *host, size_t host_len)
{
    strncpy(host, server, host_len - 1); host[host_len - 1] = 0;
    int port = SIP_PORT;
    char *colon = strrchr(host, ':');
    if (colon) {
        int p = atoi(colon + 1);
        if (p > 0 && p < 65536) port = p;
        *colon = '\0';
    }
    return port;
}

static bool resolve_server(bool log_failure)
{
    char host[sizeof(s_server)];
    int port = split_host_port(s_server, host, sizeof(host));
    if (!resolve_host(host, s_server_ip, sizeof(s_server_ip), log_failure)) return false;
    memset(&s_server_addr, 0, sizeof(s_server_addr));
    s_server_addr.sin_family = AF_INET;
    s_server_addr.sin_port = htons(port);
    s_server_addr.sin_addr.s_addr = inet_addr(s_server_ip);
    ESP_LOGI(TAG, "SIP server %s -> %s:%d", s_server, s_server_ip, port);
    return true;
}

/* The lookup while the SIP task is running. It can block for seconds (2 s for
 * a .local name, longer for a DNS name nobody answers), and it repeats for as
 * long as the server isn't found; inside the SIP loop that left calls between
 * boards unanswered meanwhile. So it runs in a task of its own that lives
 * only for the lookup (3 KB while it runs, nothing once the server is found). */
enum { DNS_IDLE = 0, DNS_RUNNING, DNS_FOUND, DNS_FAILED };
static volatile int s_dns_state;

static void dns_task(void *arg)
{
    (void)arg;
    char host[sizeof(s_server)], ip[sizeof(s_server_ip)];
    lock();
    int port = split_host_port(s_server, host, sizeof(host));
    unlock();
    bool ok = resolve_host(host, ip, sizeof(ip), false);
    lock();
    if (ok) {
        strlcpy(s_server_ip, ip, sizeof(s_server_ip));
        memset(&s_server_addr, 0, sizeof(s_server_addr));
        s_server_addr.sin_family = AF_INET;
        s_server_addr.sin_port = htons(port);
        s_server_addr.sin_addr.s_addr = inet_addr(ip);
        ESP_LOGI(TAG, "SIP server %s -> %s:%d", s_server, ip, port);
    }
    s_dns_state = ok ? DNS_FOUND : DNS_FAILED;
    unlock();
    vTaskDelete(NULL);
}

static void register_all(void)
{
    for (int i = 0; i < NLINES; i++) {
        if (!s_l[i].enabled || !s_l[i].user[0]) continue;
        s_l[i].reg_auth_tries = 0;
        ESP_LOGI(TAG, "REGISTER -> %s:%d as '%s'", s_server_ip, ntohs(s_server_addr.sin_port), s_l[i].user);
        send_register(i, true, REG_RETRY_S);
    }
}

/* Resends our outbound INVITEs (Timer A) and our final responses to inbound
 * ones (Timer G); a 2xx never ACKed ends its call (Timer H). */
static void txn_tick(int64_t now)
{
    for (int i = 0; i < NLINES; i++) {
        inv_retx_t *r = &s_inv[i];
        if (!r->active && r->msg) keep_free(&r->msg);
        ack_keep_t *a = &s_ack[i];
        if (a->msg && now >= a->until_us) keep_free(&a->msg);
        if (r->active && now >= r->next_us) {
            if (s_l[i].state != CALL_OUTGOING) {
                r->active = false;
            } else {
                udp_send(r->msg, &s_l[i].dest);
                r->interval_ms *= 2;
                r->next_us = now + (int64_t)r->interval_ms * 1000;
            }
        }

        ist_t *t = &s_ist[i];
        if (!t->call_id[0]) continue;
        if (now >= t->until_us) {
            line_t *L = &s_l[i];
            if (t->retx && t->is_2xx && L->state == CALL_ACTIVE && strcmp(L->call_id, t->call_id) == 0) {
                ESP_LOGW(TAG, "line %d: no ACK for our 200 OK in %d s -- ending the call", i, TXN_MS / 1000);
                rtp_stop(i);
                send_bye(i);
                reset_call(L);
                emit(i, VOIP_EV_CLOSED, NULL);
            }
            t->retx = false;
            t->call_id[0] = '\0';
            keep_free(&t->msg);
            continue;
        }
        if (t->retx && now >= t->next_us) {
            udp_send(t->msg, &t->to);
            t->interval_ms = t->interval_ms * 2 > T2_MS ? T2_MS : t->interval_ms * 2;
            t->next_us = now + (int64_t)t->interval_ms * 1000;
        }
    }
}

/* A received message that isn't all there: it filled the buffer (UDP drops
 * the rest), or its body is shorter than its Content-Length says. */
static bool rx_cut_short(const char *msg, int n)
{
    if (n >= RX_MAX - 1) return true;
    const char *body = strstr(msg, "\r\n\r\n");
    if (!body) return false;   /* malformed, not cut short: left to the handlers */
    char cl[16];
    if (!get_header(msg, "Content-Length", "l", cl, sizeof(cl))) return false;
    long want = strtol(cl, NULL, 10);
    return want > 0 && (long)(n - (body + 4 - msg)) < want;
}

static void sip_task(void *arg)
{
    while (!wifi_is_connected()) vTaskDelay(pdMS_TO_TICKS(500));
    wifi_get_ip_str(s_myip, sizeof(s_myip));

    /* Disabled: never resolves/registers, so voip_dial() keeps failing its
     * own existing "!s_server_ip[0]" check (ESP_ERR_INVALID_STATE) exactly
     * as it would for an unreachable server -- telephony.c's ACT_VOIP_DIAL
     * handler already treats that as "play a reorder tone," so a 555-xxxx
     * dial while disabled just does that, no changes needed there. And
     * since nothing is ever registered, no incoming call can reach this
     * board either -- whatever the SIP server does with an AOR that never
     * registers (voicemail, nothing) is between it and the caller. */
    /* The server side runs only when enabled and configured; home-network
     * calls (a home number on any line) need the socket either way. */
    bool server_on = s_voip_enabled && s_server[0];
    if (!server_on) {
        ESP_LOGI(TAG, "%s", !s_voip_enabled ? "VoIP disabled (Settings -> VOIP) -- not registering"
                                             : "no SIP server configured -- server calls are off");
    }
    if (!server_on && !voip_home_active()) {
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    s_sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_port = htons(SIP_PORT),
                                 .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (s_sock < 0 || bind(s_sock, (struct sockaddr *)&local, sizeof(local)) < 0) {
        ESP_LOGE(TAG, "SIP socket bind :%d failed", SIP_PORT);
        if (s_sock >= 0) { close(s_sock); s_sock = -1; }   /* or each later start leaks one */
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    /* 100 ms: the timers below resend at 500 ms and up, so they stay on time. */
    struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
    setsockopt(s_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (server_on && resolve_server(true)) { lock(); register_all(); unlock(); }

    char *msg = malloc(RX_MAX);
    if (!msg) {
        /* Leave it startable again (voip_set_home_number()), not marked as running for ever. */
        ESP_LOGE(TAG, "no memory for the SIP receive buffer -- SIP is off until a restart");
        close(s_sock);
        s_sock = -1;
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    int64_t next_resolve = 0;
    int resolve_fails = 0;      /* consecutive failed lookups; 0 = none pending */
    uint32_t last_ip = 0;       /* our last non-zero station address */
    while (1) {
        struct sockaddr_in src; socklen_t sl = sizeof(src);
        int n = recvfrom(s_sock, msg, RX_MAX - 1, 0, (struct sockaddr *)&src, &sl);
        if (n > 0) {
            msg[n] = '\0';
            char first[80]; size_t fl = 0;
            while (fl < sizeof(first) - 1 && msg[fl] && msg[fl] != '\r') { first[fl] = msg[fl]; fl++; }
            first[fl] = '\0';
            bool response = strncmp(msg, "SIP/2.0", 7) == 0;
            /* Keep-alives and registration refreshes come every few seconds and used to push everything else out of
             * the 8 KB log within ten minutes: debug level. Refused registrations are logged by reg_failed(). */
            bool routine = strncmp(msg, "OPTIONS ", 8) == 0;
            if (response) {
                char cs[40] = "";
                routine = get_header(msg, "CSeq", NULL, cs, sizeof(cs)) && strstr(cs, "REGISTER");
            }
            if (routine) ESP_LOGD(TAG, "rx %d from %s: %s", n, inet_ntoa(src.sin_addr), first);
            else         ESP_LOGI(TAG, "rx %d from %s: %s", n, inet_ntoa(src.sin_addr), first);
            lock();
            if (rx_cut_short(msg, n)) {
                /* Acting on part of a message loses its SDP or headers
                 * quietly. Refuse a request from the server (513), so it
                 * fails visibly there too; anything else is only dropped. */
                ESP_LOGW(TAG, "dropped a %d-byte message from %s: longer than its %d-byte buffer"
                         " or its Content-Length", n, inet_ntoa(src.sin_addr), RX_MAX - 1);
                char cid[80];
                if (!response && from_server(&src) && strncmp(msg, "ACK ", 4) != 0 &&
                    get_header(msg, "Call-ID", "i", cid, sizeof(cid))) {
                    char method[16] = "";
                    sscanf(msg, "%15s", method);
                    respond_stateless(msg, &src, cid, 513, "Message Too Large", method, 0, NULL, false);
                }
            } else if (response) {
                handle_response(msg, &src);
            } else {
                handle_request(msg, &src);
            }
            unlock();
        }
        int64_t now = esp_timer_get_time();
        lock();
        retx_tick(now);
        txn_tick(now);
        /* An INVITE nobody answered in time (see INVITE_HOTLINE_MS): CANCEL it
         * and end the call, rather than leave the line waiting until on-hook. */
        for (int i = 0; i < NLINES; i++) {
            line_t *L = &s_l[i];
            if (L->state != CALL_OUTGOING || !L->invite_deadline_us || now < L->invite_deadline_us) continue;
            ESP_LOGW(TAG, "line %d: no %s to INVITE %s in %d s -- cancelling", i,
                     L->hotline ? "answer" : "response", L->dial_uri,
                     (L->hotline ? INVITE_HOTLINE_MS : INVITE_NORESP_MS) / 1000);
            send_cancel(i);
            zombie_arm(i);
            if (L->early_media) rtp_stop(i);
            L->last_result = VOIP_RESULT_TIMEOUT;
            reset_call(L);
            emit(i, VOIP_EV_CLOSED, NULL);
        }
        for (int i = 0; i < NLINES; i++) {
            /* Not gated on s_l[i].registered: this timer now also covers
             * initial registration (register_all() arms it the same way
             * send_register() always does), so a line stuck never having
             * registered at all -- e.g. its very first REGISTER's response
             * lost -- retries instead of waiting forever. */
            if (s_unreg[i].active && s_unreg[i].due) { s_unreg[i].due = false; unreg_send(i); }
            if (s_l[i].reg_refresh_at_us && now >= s_l[i].reg_refresh_at_us) {
                s_l[i].reg_refresh_at_us = 0;
                s_l[i].reg_auth_tries = 0;
                if (s_voip_enabled && s_l[i].user[0] && s_server_ip[0]) send_register(i, true, REG_RETRY_S);
            }
            if (s_unreg[i].active && now >= s_unreg[i].until_us) s_unreg[i].active = false;
        }
        /* The board moved to another network, or its address changed (DHCP):
         * what we resolved and registered on the old one is stale, and the
         * Contact address in our registrations is wrong. Start over rather
         * than keep sending credentials to whatever now sits at the old
         * server address. Address 0 is just a Wi-Fi drop; only a different
         * non-zero address counts. */
        {
            esp_netif_ip_info_t ii;
            esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            uint32_t cur = (sta && esp_netif_get_ip_info(sta, &ii) == ESP_OK) ? ii.ip.addr : 0;
            if (cur) {
                if (last_ip && cur != last_ip) {
                    wifi_get_ip_str(s_myip, sizeof(s_myip));   /* home calls name us by address */
                    ESP_LOGI(TAG, "network address changed -- looking up '%s' again", s_server);
                    s_server_ip[0] = '\0';
                    for (int i = 0; i < NLINES; i++) {
                        s_l[i].registered = false;
                        s_l[i].reg_refresh_at_us = 0;
                    }
                    resolve_fails = 0;
                    next_resolve = 0;
                }
                last_ip = cur;
            }
        }
        unlock();

        /* Keep looking, for as long as it takes: the server may simply not be
         * on this network (away from home) or not up yet. Back off from 5 s to
         * once a minute so a board that's away doesn't spend its life
         * querying, and say so once instead of every attempt. */
        if (server_on && !s_server_ip[0] && s_server[0] && s_dns_state == DNS_IDLE && now >= next_resolve) {
            s_dns_state = DNS_RUNNING;
            if (xTaskCreate(dns_task, "sip_dns", 3072, NULL, tskIDLE_PRIORITY + 2, NULL) != pdPASS)
                s_dns_state = DNS_FAILED;   /* no memory right now: counts as a failed try */
        }
        if (s_dns_state == DNS_FOUND || s_dns_state == DNS_FAILED) {
            bool found = s_dns_state == DNS_FOUND && s_server_ip[0];   /* cleared: our address changed meanwhile */
            s_dns_state = DNS_IDLE;
            bool first = (resolve_fails == 0);
            if (found) {
                if (resolve_fails > 0) {
                    ESP_LOGI(TAG, "SIP server '%s' found after %d attempt%s", s_server,
                             resolve_fails + 1, resolve_fails ? "s" : "");
                }
                resolve_fails = 0;
                lock();
                register_all();
                unlock();
            } else {
                resolve_fails++;
                int wait_s = 5;
                for (int i = 1; i < resolve_fails && wait_s < 60; i++) wait_s *= 2;
                if (wait_s > 60) wait_s = 60;
                next_resolve = now + (int64_t)wait_s * 1000000;
                if (first) {
                    ESP_LOGW(TAG, "SIP server '%s' not found on this network -- will keep "
                                  "looking (every %d s at first, then once a minute)",
                             s_server, 5);
                } else if (resolve_fails % 20 == 0) {
                    ESP_LOGI(TAG, "still looking for SIP server '%s' (%d tries)",
                             s_server, resolve_fails);
                }
            }
        }
    }
    free(msg);
}

/* ---------- config ---------- */

static void load_config(void)
{
    /* No default server -- ships unconfigured, like CONFIG_WIFI_SSID.
     * Set via the web UI or `sip_set` (see bringup.c). */
    strncpy(s_server, "", sizeof(s_server) - 1);
    s_l[0].user[0] = s_l[1].user[0] = '\0'; /* unconfigured until a number is set */
    s_l[0].enabled = s_l[1].enabled = true;

    nvs_handle_t h;
    if (nvs_open(VOIP_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t sz;
    sz = sizeof(s_server);   nvs_get_str(h, "server", s_server, &sz);
    sz = sizeof(s_l[0].user); nvs_get_str(h, "user0", s_l[0].user, &sz);
    sz = sizeof(s_l[0].pass); nvs_get_str(h, "pass0", s_l[0].pass, &sz);
    sz = sizeof(s_l[1].user); nvs_get_str(h, "user1", s_l[1].user, &sz);
    sz = sizeof(s_l[1].pass); nvs_get_str(h, "pass1", s_l[1].pass, &sz);
    /* NVS key kept as "provpass" (its name from before the auto-provisioner
     * flow was removed) so a board upgraded from an older build doesn't
     * silently lose an already-saved secret. */
    sz = sizeof(s_setup_pass); nvs_get_str(h, "provpass", s_setup_pass, &sz);
    uint8_t en = 1;
    if (nvs_get_u8(h, "enabled", &en) == ESP_OK) s_voip_enabled = (en != 0);
    for (int i = 0; i < NLINES; i++) {
        char key[8];
        uint8_t m = 0;
        snprintf(key, sizeof(key), "ptmode%d", i);
        if (nvs_get_u8(h, key, &m) == ESP_OK && m <= VOIP_DIAL_SERVER) s_pt[i].mode = m;
        char v[sizeof(s_pt[i].hotline)];
        snprintf(key, sizeof(key), "pthot%d", i);
        sz = sizeof(v);
        if (nvs_get_str(h, key, v, &sz) == ESP_OK && voip_pt_hotline_valid(v))
            strlcpy(s_pt[i].hotline, v, sizeof(s_pt[i].hotline));
        snprintf(key, sizeof(key), "ptesc%d", i);
        sz = sizeof(v);
        if (nvs_get_str(h, key, v, &sz) == ESP_OK && voip_pt_escape_valid(v))
            strlcpy(s_pt[i].escape, v, sizeof(s_pt[i].escape));
    }
    uint8_t fb = 1;
    if (nvs_get_u8(h, "ptfall", &fb) == ESP_OK) s_pt_fallback = (fb != 0);
    nvs_close(h);
}

/* ---------- public API (voip.h) ---------- */

esp_err_t voip_init(voip_event_cb cb, void *ctx)
{
    s_cb = cb;
    s_ctx = ctx;
    if (!s_lock) s_lock = xSemaphoreCreateRecursiveMutex();
    for (int i = 0; i < NLINES; i++) { reset_call(&s_l[i]); s_l[i].peer_event_pt = -1; }
    load_config();
    if (!s_setup_pass[0]) {
        /* Per-board default so every board's prompt-sync secret differs. No
         * 0/O/1/l/I -- it gets read off a screen and retyped. */
        static const char ALPHABET[] = "abcdefghjkmnpqrstuvwxyz23456789";
        char pw[11];
        for (int i = 0; i < 10; i++) pw[i] = ALPHABET[esp_random() % (sizeof(ALPHABET) - 1)];
        pw[10] = '\0';
        voip_set_setup_password(pw);
        ESP_LOGI(TAG, "generated a default setup password");
    }
    ESP_LOGI(TAG, "VoIP UA init (server '%s', users '%s'/'%s')",
             s_server, s_l[0].user, s_l[1].user);
    /* 8 KB: the send_*() helpers each put a 1600-byte SIP datagram on the
     * stack, called nested inside the recvfrom handlers. */
    xTaskCreate(sip_task, "sip", 12288, NULL, 5, &s_task);
    return ESP_OK;
}

esp_err_t voip_register(const voip_account_t *acct)
{
    if (acct && acct->line >= 0 && acct->line < NLINES && s_server_ip[0]) {
        lock();
        s_l[acct->line].reg_auth_tries = 0;
        if (s_l[acct->line].user[0]) send_register(acct->line, true, REG_RETRY_S);
        unlock();
        return ESP_OK;
    }
    return ESP_ERR_INVALID_STATE;
}

bool voip_is_registered(int line)
{
    return (line >= 0 && line < NLINES) && s_l[line].registered;
}

bool voip_call_active(void)
{
    for (int i = 0; i < NLINES; i++) if (s_l[i].state != CALL_IDLE) return true;
    return false;
}

/* An outbound call through the server to `ext`. hotline: the pass-through
 * dial-tone call, which must be answered within INVITE_HOTLINE_MS. */
static esp_err_t dial_server_locked(int line, const char *ext, bool hotline)
{
    if (!s_server_ip[0]) return ESP_ERR_INVALID_STATE;
    line_t *L = &s_l[line];
    if (L->state != CALL_IDLE) return ESP_ERR_INVALID_STATE;

    snprintf(L->dial_uri, sizeof(L->dial_uri), "sip:%s@%s", ext, s_server);
    strncpy(L->remote_uri, L->dial_uri, sizeof(L->remote_uri) - 1);

    L->local_call = false;
    L->dest = s_server_addr;
    rand_hex(L->call_id, sizeof(L->call_id));
    rand_hex(L->from_tag, sizeof(L->from_tag));
    rand_hex(L->branch, sizeof(L->branch));
    L->to_tag[0] = 0;
    L->cseq = 0;
    L->call_auth_tries = 0;
    L->hotline = hotline;
    L->last_result = 0;
    L->last_cause = 0;
    L->invite_deadline_us = esp_timer_get_time() +
        (int64_t)(hotline ? INVITE_HOTLINE_MS : INVITE_NORESP_MS) * 1000;
    L->state = CALL_OUTGOING;
    send_invite(line, NULL);
    ESP_LOGI(TAG, "line %d: dialing %s%s", line, L->dial_uri, hotline ? " (server dial tone)" : "");
    return ESP_OK;
}

static esp_err_t dial_server(int line, const char *ext, bool hotline)
{
    lock();
    esp_err_t r = dial_server_locked(line, ext, hotline);
    unlock();
    return r;
}

esp_err_t voip_dial(int line, const char *number)
{
    if (line < 0 || line >= NLINES || !number) return ESP_ERR_INVALID_ARG;
    /* "555xxxx" -> extension "xxxx" (matches the Pi's 555-prefix scheme). */
    const char *ext = number;
    if (strncmp(number, "555", 3) == 0 && strlen(number) > 3) ext = number + 3;
    return dial_server(line, ext, false);
}

esp_err_t voip_dial_number(int line, const char *number)
{
    if (line < 0 || line >= NLINES || !number) return ESP_ERR_INVALID_ARG;
    size_t n = strlen(number);
    if (n < 1 || n > 23 || strspn(number, "0123456789*") != n) return ESP_ERR_INVALID_ARG;
    return dial_server(line, number, false);
}

esp_err_t voip_dial_exten(int line, const char *exten)
{
    if (line < 0 || line >= NLINES || !voip_pt_hotline_valid(exten)) return ESP_ERR_INVALID_ARG;
    return dial_server(line, exten, true);
}

static esp_err_t send_dtmf_locked(int line, char key)
{
    if (line < 0 || line >= NLINES) return ESP_ERR_INVALID_ARG;
    int code = rtp_event_code(key);
    if (code < 0) return ESP_ERR_INVALID_ARG;
    if (s_l[line].state != CALL_ACTIVE) return ESP_ERR_INVALID_STATE;
    return rtp_send_event(line, (uint8_t)code);
}

esp_err_t voip_send_dtmf(int line, char key)
{
    lock();
    esp_err_t r = send_dtmf_locked(line, key);
    unlock();
    return r;
}

int voip_last_result(int line)
{
    return (line >= 0 && line < NLINES) ? s_l[line].last_result : 0;
}

int voip_last_cause(int line)
{
    return (line >= 0 && line < NLINES) ? s_l[line].last_cause : 0;
}

static esp_err_t dial_local_locked(int line, const char *ip, uint16_t port, const char *number)
{
    if (line < 0 || line >= NLINES || !ip || !number) return ESP_ERR_INVALID_ARG;
    if (s_sock < 0) return ESP_ERR_INVALID_STATE;
    line_t *L = &s_l[line];
    if (L->state != CALL_IDLE || !L->home[0]) return ESP_ERR_INVALID_STATE;
    memset(&L->dest, 0, sizeof(L->dest));
    L->dest.sin_family = AF_INET;
    L->dest.sin_port = htons(port ? port : SIP_PORT);
    L->dest.sin_addr.s_addr = inet_addr(ip);
    L->local_call = true;
    if (!port || port == SIP_PORT) snprintf(L->dial_uri, sizeof(L->dial_uri), "sip:%s@%s", number, ip);
    else snprintf(L->dial_uri, sizeof(L->dial_uri), "sip:%s@%s:%u", number, ip, (unsigned)port);
    strncpy(L->remote_uri, L->dial_uri, sizeof(L->remote_uri) - 1);
    rand_hex(L->call_id, sizeof(L->call_id));
    rand_hex(L->from_tag, sizeof(L->from_tag));
    rand_hex(L->branch, sizeof(L->branch));
    L->to_tag[0] = 0;
    L->cseq = 0;
    L->call_auth_tries = 0;
    L->last_result = 0;
    L->last_cause = 0;
    L->invite_deadline_us = esp_timer_get_time() + (int64_t)INVITE_NORESP_MS * 1000;
    L->state = CALL_OUTGOING;
    send_invite(line, NULL);
    ESP_LOGI(TAG, "line %d: calling home number %s at %s", line, number, ip);
    return ESP_OK;
}

esp_err_t voip_dial_local(int line, const char *ip, const char *number)
{
    lock();
    esp_err_t r = dial_local_locked(line, ip, SIP_PORT, number);
    unlock();
    return r;
}

esp_err_t voip_dial_target(int line, const char *ip, uint16_t port, const char *user)
{
    lock();
    esp_err_t r = dial_local_locked(line, ip, port, user);
    unlock();
    return r;
}

void voip_set_home_number(int line, const char *number)
{
    if (line < 0 || line >= NLINES) return;
    lock();
    strlcpy(s_l[line].home, number ? number : "", sizeof(s_l[line].home));
    unlock();
    /* The SIP task exits at boot when there's nothing for it to do; a home
     * number set later needs it running. */
    if (s_l[line].home[0] && !s_task && s_cb) {
        xTaskCreate(sip_task, "sip", 12288, NULL, 5, &s_task);
    }
}

bool voip_home_active(void)
{
    for (int i = 0; i < NLINES; i++) if (s_l[i].home[0]) return true;
    return false;
}

static esp_err_t answer_locked(int line)
{
    if (line < 0 || line >= NLINES) return ESP_ERR_INVALID_ARG;
    line_t *L = &s_l[line];
    if (L->state != CALL_INCOMING) return ESP_ERR_INVALID_STATE;
    /* Media first: the 200 OK commits the caller to the call, so only send
     * it once RTP is running. The offer was checked before we rang. */
    rtp_set_event_pt(line, L->peer_event_pt);
    if (!L->peer_rtp_port || rtp_start(line, L->peer_rtp_ip, L->peer_rtp_port) != ESP_OK) {
        ESP_LOGE(TAG, "line %d: couldn't start RTP -- refusing the call (500)", line);
        ist_send_final(line, L, 500, "Server Internal Error", false);
        rtp_stop(line);
        reset_call(L);
        return ESP_FAIL;
    }
    rtp_apply_direction(line, L->sdp_dir);
    ist_send_final(line, L, 200, "OK", true);
    L->state = CALL_ACTIVE;
    emit(line, VOIP_EV_ANSWERED, NULL);
    return ESP_OK;
}

esp_err_t voip_answer(int line)
{
    lock();
    esp_err_t r = answer_locked(line);
    unlock();
    return r;
}

esp_err_t voip_busy(int line)
{
    if (line < 0 || line >= NLINES) return ESP_ERR_INVALID_ARG;
    lock();
    line_t *L = &s_l[line];
    esp_err_t r = ESP_ERR_INVALID_STATE;
    if (L->state == CALL_INCOMING) {
        ist_send_final(line, L, 486, "Busy Here", false);
        rtp_stop(line);
        reset_call(L);
        ESP_LOGI(TAG, "line %d: phone in use -- caller gets busy (486)", line);
        r = ESP_OK;
    }
    unlock();
    return r;
}

static esp_err_t hangup_locked(int line)
{
    if (line < 0 || line >= NLINES) return ESP_ERR_INVALID_ARG;
    line_t *L = &s_l[line];
    switch (L->state) {
        /* Answered call: BYE. Still-ringing outbound call: CANCEL, not BYE
         * -- BYE only applies to an established dialog (needs a to_tag
         * from a final response we don't have yet); sending it here used
         * to produce a malformed request Asterisk couldn't match to
         * anything, so it never learned we hung up and just left the
         * callee ringing until answered or its own timeout. */
        /* RTP stops first, so its last packets and the RTCP BYE reach the
         * far end before our BYE ends the session there (after it, they
         * only draw ICMP port-unreachables). */
        case CALL_ACTIVE:   rtp_stop(line); send_bye(line); break;
        case CALL_OUTGOING: send_cancel(line); zombie_arm(line); break;
        case CALL_INCOMING: ist_send_final(line, L, 603, "Decline", false); break;
        default: break;
    }
    rtp_stop(line);
    reset_call(L);
    return ESP_OK;
}

esp_err_t voip_hangup(int line)
{
    lock();
    esp_err_t r = hangup_locked(line);
    unlock();
    return r;
}

const char *voip_peer_name(int line)
{
    if (line < 0 || line >= NLINES) return "";
    return s_l[line].remote_name;
}

/* Static scratch, not a line_t field: the user part is only ever needed
 * transiently (telephony copies it into its own state on the ringing
 * event), so deriving it on demand beats carrying another buffer per line
 * that has to be kept in sync with remote_uri. */
const char *voip_peer_number(int line)
{
    static char num[40];
    if (line < 0 || line >= NLINES || !s_l[line].remote_uri[0]) return "";
    uri_user(s_l[line].remote_uri, num, sizeof(num));
    return num;
}

bool voip_is_stub(void) { return false; }

const char *voip_server(void) { return s_server; }

const char *voip_user(int line)
{
    if (line < 0 || line >= NLINES) return "";
    return s_l[line].user;
}

const char *voip_pass(int line)
{
    if (line < 0 || line >= NLINES) return "";
    return s_l[line].pass;
}

const char *voip_setup_password(void) { return s_setup_pass; }

/* ---------- runtime config setter (console/web) ---------- */

esp_err_t voip_set_config(const char *server, const char *user0, const char *pass0,
                          const char *user1, const char *pass1)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(VOIP_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    if (server) nvs_set_str(h, "server", server);
    if (user0)  nvs_set_str(h, "user0", user0);
    if (pass0)  nvs_set_str(h, "pass0", pass0);
    if (user1)  nvs_set_str(h, "user1", user1);
    if (pass1)  nvs_set_str(h, "pass1", pass1);
    err = nvs_commit(h);
    nvs_close(h);

    if (err != ESP_OK) return err;

    /* The in-RAM copy changes now too (the web UI shows it). A line whose
     * account changed -- another user or server, or released ("") -- first
     * unregisters the old one, so its calls stop coming here, then
     * registers the new one: at once on the same server, after looking the
     * new one up otherwise. A new password alone just re-registers. VoIP
     * turned on, or a first server, still waits for a reboot (the SIP task
     * only starts looking for a server at boot). */
    lock();
    const char *users[NLINES] = { user0, user1 }, *passes[NLINES] = { pass0, pass1 };
    bool server_changed = server && strcmp(server, s_server) != 0;
    bool acct_changed[NLINES], pass_changed[NLINES];
    for (int i = 0; i < NLINES; i++) {
        acct_changed[i] = server_changed || (users[i] && strcmp(users[i], s_l[i].user) != 0);
        pass_changed[i] = passes[i] && strcmp(passes[i], s_l[i].pass) != 0;
        if (acct_changed[i]) unreg_start(i);
    }
    if (server) strlcpy(s_server, server, sizeof(s_server));
    for (int i = 0; i < NLINES; i++) {
        if (users[i])  strlcpy(s_l[i].user, users[i], sizeof(s_l[i].user));
        if (passes[i]) strlcpy(s_l[i].pass, passes[i], sizeof(s_l[i].pass));
    }
    if (server_changed) {
        s_server_ip[0] = '\0';   /* the SIP task looks it up and registers every line */
    } else {
        int64_t now = esp_timer_get_time();
        for (int i = 0; i < NLINES; i++) {
            if (!acct_changed[i] && !pass_changed[i]) continue;
            s_l[i].reg_fails = 0;
            s_l[i].reg_refresh_at_us = s_l[i].user[0] ? now : 0;
        }
    }
    unlock();

    ESP_LOGI(TAG, "VoIP config saved%s", server_changed ? "; looking up the new server" : "");
    return err;
}

bool voip_server_found(void)
{
    return s_server_ip[0] != '\0';
}

bool voip_is_enabled(void)
{
    return s_voip_enabled;
}

esp_err_t voip_set_enabled(bool enabled)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(VOIP_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, "enabled", enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;
    /* Turning VoIP off unregisters every line now, so the server stops
     * sending calls here. Turning it back on re-registers if the SIP task is
     * already running with a server found; otherwise (off at boot) it waits
     * for a reboot, as the SIP task only starts looking for one then. */
    lock();
    bool was = s_voip_enabled;
    s_voip_enabled = enabled;
    if (was && !enabled) {
        for (int i = 0; i < NLINES; i++) unreg_start(i);
    } else if (!was && enabled && s_server_ip[0]) {
        for (int i = 0; i < NLINES; i++)
            if (s_l[i].user[0]) s_l[i].reg_refresh_at_us = esp_timer_get_time();
    }
    unlock();
    ESP_LOGI(TAG, "VoIP %s", enabled ? "enabled" : "disabled -- unregistered");
    return err;
}

esp_err_t voip_set_setup_password(const char *password)
{
    if (!password) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(VOIP_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_str(h, "provpass", password); /* key name: see load_config()'s comment */
    strncpy(s_setup_pass, password, sizeof(s_setup_pass) - 1);
    s_setup_pass[sizeof(s_setup_pass) - 1] = '\0';
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* ---------- SIP pass-through settings ---------- */

bool voip_pt_hotline_valid(const char *s)
{
    if (!s) return false;
    size_t n = strlen(s);
    if (n < 1 || n > 31) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

bool voip_pt_escape_valid(const char *s)
{
    if (!s) return true;
    size_t n = strlen(s);
    if (n > 7) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || c == '*' || c == '#')) return false;
    }
    return true;
}

voip_pt_cfg_t voip_pt_get(int line)
{
    if (line < 0 || line >= NLINES) {
        voip_pt_cfg_t none = { .mode = VOIP_DIAL_LOCAL, .hotline = "dialtone", .escape = "" };
        return none;
    }
    return s_pt[line];
}

esp_err_t voip_pt_set(int line, const voip_pt_cfg_t *cfg)
{
    if (line < 0 || line >= NLINES || !cfg) return ESP_ERR_INVALID_ARG;
    if (!voip_pt_hotline_valid(cfg->hotline) || !voip_pt_escape_valid(cfg->escape) ||
        cfg->mode > VOIP_DIAL_SERVER)
        return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(VOIP_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    char key[8];
    snprintf(key, sizeof(key), "ptmode%d", line);
    err = nvs_set_u8(h, key, cfg->mode);
    snprintf(key, sizeof(key), "pthot%d", line);
    if (err == ESP_OK) err = nvs_set_str(h, key, cfg->hotline);
    snprintf(key, sizeof(key), "ptesc%d", line);
    if (err == ESP_OK) err = nvs_set_str(h, key, cfg->escape);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    /* Unlike the server settings, nothing caches these at boot: telephony
     * reads them at each off-hook, so the next pickup already uses them. */
    if (err == ESP_OK) {
        s_pt[line].mode = cfg->mode;
        strlcpy(s_pt[line].hotline, cfg->hotline, sizeof(s_pt[line].hotline));
        strlcpy(s_pt[line].escape, cfg->escape, sizeof(s_pt[line].escape));
        static const char *const NAMES[] = { "this phone's codes", "the server's dial tone (DISA)",
                                             "server numbers, collected by this phone" };
        ESP_LOGI(TAG, "line %d: dials %s (dial tone extension '%s', local codes prefix '%s')",
                 line, NAMES[cfg->mode], cfg->hotline, cfg->escape);
    }
    return err;
}

bool voip_pt_fallback(void)
{
    return s_pt_fallback;
}

esp_err_t voip_pt_set_fallback(bool on)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(VOIP_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, "ptfall", on ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) s_pt_fallback = on;
    return err;
}

/* ---------- number-availability probe (web UI: check before you commit) ----------
 *
 * Fires a standalone SIP OPTIONS at sip:<number>@<server> from a throwaway
 * socket/port -- entirely separate from s_sock/sip_task's registered lines,
 * so it's safe to call before VoIP is even configured, or against a server
 * that isn't the one currently in use.
 *
 * Interpreting the result is inherently best-effort: this project uses one
 * value (voip_user()) as both the SIP username and the dialable extension,
 * so "is this number free" really means "does an endpoint/AOR by this name
 * already exist". A clean 404 from Asterisk is a reliable "no such thing" --
 * anything else (2xx, 401/403 challenging for auth, a redirect, or no
 * response at all within the timeout) is reported as NOT confirmed free,
 * since a false "it's free" is the failure mode that actually causes a
 * collision. This is a convenience check, not a substitute for confirming
 * on the server itself (`asterisk -rx "pjsip show endpoint <number>"`). */
esp_err_t voip_probe_number(const char *server, const char *number, voip_probe_result_t *out_result)
{
    *out_result = VOIP_PROBE_UNKNOWN;
    if (!server || !server[0] || !number || !number[0]) return ESP_ERR_INVALID_ARG;

    char ip[16], host[64];
    int port = split_host_port(server, host, sizeof(host));
    if (!resolve_host(host, ip, sizeof(ip), true)) return ESP_ERR_NOT_FOUND;

    char my_ip[16];
    wifi_get_ip_str(my_ip, sizeof(my_ip));
    if (!my_ip[0] || strcmp(my_ip, "0.0.0.0") == 0) return ESP_ERR_INVALID_STATE;

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return ESP_ERR_NO_MEM;
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(sock, (struct sockaddr *)&local, sizeof(local)) < 0) { close(sock); return ESP_FAIL; }
    socklen_t local_len = sizeof(local);
    getsockname(sock, (struct sockaddr *)&local, &local_len);
    uint16_t my_port = ntohs(local.sin_port);

    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(port) };
    to.sin_addr.s_addr = inet_addr(ip);

    char branch[40], from_tag[24], call_id[32];
    rand_hex(branch, sizeof(branch));
    rand_hex(from_tag, sizeof(from_tag));
    rand_hex(call_id, sizeof(call_id));
    char buf[MSG_MAX];
    int n = snprintf(buf, sizeof(buf),
        "OPTIONS sip:%s@%s SIP/2.0\r\n"
        "Via: SIP/2.0/UDP %s:%d;branch=z9hG4bK%s;rport\r\n"
        "Max-Forwards: 70\r\n"
        "From: <sip:probe@%s>;tag=%s\r\n"
        "To: <sip:%s@%s>\r\n"
        "Call-ID: %s\r\n"
        "CSeq: 1 OPTIONS\r\n"
        "Contact: <sip:probe@%s:%d>\r\n"
        "User-Agent: RotaryPhone-ESP32\r\n"
        "Content-Length: 0\r\n\r\n",
        number, server,
        my_ip, my_port, branch,
        server, from_tag,
        number, server,
        call_id,
        my_ip, my_port);
    if (n <= 0 || n >= (int)sizeof(buf)) { close(sock); return ESP_ERR_INVALID_SIZE; }
    sendto(sock, buf, n, 0, (const struct sockaddr *)&to, sizeof(to));

    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    int64_t deadline = esp_timer_get_time() + 2000000;
    int final_code = 0;
    while (esp_timer_get_time() < deadline) {
        int r = recvfrom(sock, buf, sizeof(buf) - 1, 0, NULL, NULL);
        if (r <= 0) break; /* timeout or error -- no more coming */
        buf[r] = '\0';
        if (strncmp(buf, "SIP/2.0 ", 8) != 0) continue; /* not a status line */
        int code = atoi(buf + 8);
        if (code >= 200) { final_code = code; break; } /* final response; stop */
        /* 1xx provisional -- keep waiting for the final response */
    }
    close(sock);

    if (final_code == 404) *out_result = VOIP_PROBE_FREE;
    else if (final_code > 0) *out_result = VOIP_PROBE_TAKEN;
    else *out_result = VOIP_PROBE_UNKNOWN;
    ESP_LOGI(TAG, "probe %s@%s -> SIP %d (%s)", number, server, final_code,
             *out_result == VOIP_PROBE_FREE ? "free" :
             *out_result == VOIP_PROBE_TAKEN ? "taken" : "unknown");
    return ESP_OK;
}
