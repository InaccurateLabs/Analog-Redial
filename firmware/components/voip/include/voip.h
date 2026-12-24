/*
 * voip.h — SIP/RTP call backend interface (the VoIP "seam").
 *
 * This interface is defined NOW so the telephony state machine can be written
 * against it, even though the SIP/RTP implementation is the final milestone.
 * The current implementation (voip.c) is a stub that reports "not registered"
 * and returns ESP_ERR_NOT_SUPPORTED for calls, but exercises the event path so
 * the FSM wiring can be tested.
 *
 * Audio plumbing (when implemented):
 *   downlink (network -> phone): resample G.711 8k -> engine rate, audio_ext_write()
 *   uplink   (phone -> network): audio_rx_read(), resample engine rate -> 8k, encode
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VOIP_EV_REGISTERED = 0,
    VOIP_EV_REGISTER_FAILED,
    VOIP_EV_INCOMING,   /* a call is ringing on .line; remote in .peer */
    VOIP_EV_ANSWERED,   /* media is up */
    VOIP_EV_CLOSED,     /* remote/again hung up */
    VOIP_EV_RINGING,    /* outbound: the far end rings (180, or 183 without media) */
    VOIP_EV_EARLY_MEDIA,/* outbound: the far end's audio plays before the answer (183 with SDP) */
} voip_event_type_t;

typedef struct {
    int               line;
    voip_event_type_t type;
    char              peer[64];
} voip_event_t;

typedef void (*voip_event_cb)(const voip_event_t *ev, void *ctx);

typedef struct {
    const char *user;       /* SIP user/extension, e.g. "1000" */
    const char *password;
    const char *domain;     /* registrar / PBX, e.g. "sip.example.com" */
    const char *outbound;   /* optional proxy */
    int         line;       /* which phone line this account maps to */
} voip_account_t;

/* Initialize the VoIP subsystem (Wi-Fi must already be connected for the real
 * implementation; the stub ignores this). */
esp_err_t voip_init(voip_event_cb cb, void *ctx);

/* Register an account for a line. */
esp_err_t voip_register(const voip_account_t *acct);

bool      voip_is_registered(int line);

/* True while any line has a VoIP call ringing, dialing or connected. */
bool      voip_call_active(void);

/* Place an outbound call. number is the dialed string (e.g. "5551234"); the
 * implementation maps it to a SIP URI, dropping a leading 555 (the
 * bring-up console's sip_call). */
esp_err_t voip_dial(int line, const char *number);

/* Place an outbound call to `number` exactly as given (digits and *, up to
 * 23): what the dial plan or the line's dialing mode decided to send. */
esp_err_t voip_dial_number(int line, const char *number);

/* SIP pass-through: call `exten` on the server as is (no 555 stripping; it
 * may be a name such as "dialtone"). Asterisk answers it with DISA(), plays
 * dial tone and collects the number from the digits voip_send_dtmf() sends.
 * Unlike voip_dial(), the call ends (VOIP_EV_CLOSED, voip_last_result() =
 * VOIP_RESULT_TIMEOUT) if it isn't answered within 3 s. */
esp_err_t voip_dial_exten(int line, const char *exten);

/* Sends one dialed key ('0'-'9', '*', '#') to the far end of an answered
 * call, as an RFC 4733 telephone-event (in-band DTMF if the far end offered
 * none). Queued: returns at once. ESP_ERR_INVALID_STATE with no media up. */
esp_err_t voip_send_dtmf(int line, char key);

/* How the last outbound call on `line` went: 0 (none yet, or still going),
 * 200 when answered, the SIP final code it failed with (404, 486, 503 ...),
 * or one of these. */
#define VOIP_RESULT_TIMEOUT  (-1)   /* no answer in time; we sent CANCEL */
#define VOIP_RESULT_NO_MEDIA (-2)   /* answered, but RTP couldn't start */
int voip_last_result(int line);

/* The Q.850 cause the last outbound call's failure gave in a Reason header,
 * 0 if none: 17 user busy, 21 call rejected, ... Servers don't agree on
 * the SIP code for a declined call (Asterisk sends 403); the cause does. */
int voip_last_cause(int line);

/* How a line dials, per line ("voip" NVS namespace). Unlike the server
 * settings these apply from the next off-hook, no reboot.
 *  LOCAL   (default) the board's own dial tone and codes; a number starting
 *          with the SIP prefix (dialplan_sip_prefix()) goes to the server.
 *  SERVER  the board's own dial tone; it collects the number and sends it to
 *          the server (the pause or # ends it). A call that starts with
 *          `escape` goes to the board's codes instead.
 *  DISA    lifting the handset calls `hotline` on the server, which gives
 *          dial tone and collects every digit itself; `escape` as above.
 * `escape` ("" = none) is the local codes prefix. Stored values: LOCAL 0 and
 * DISA 1 are what the old on/off switch saved. */
typedef enum {
    VOIP_DIAL_LOCAL  = 0,
    VOIP_DIAL_DISA   = 1,
    VOIP_DIAL_SERVER = 2,
} voip_dial_mode_t;
typedef struct {
    uint8_t mode;       /* voip_dial_mode_t */
    char hotline[32];   /* 1-31 of A-Z a-z 0-9 - _ */
    char escape[8];     /* 0-7 of 0-9 * # */
} voip_pt_cfg_t;
voip_pt_cfg_t voip_pt_get(int line);
esp_err_t     voip_pt_set(int line, const voip_pt_cfg_t *cfg); /* ESP_ERR_INVALID_ARG on a bad value */
bool          voip_pt_hotline_valid(const char *s);
bool          voip_pt_escape_valid(const char *s);
/* When the server can't give dial tone (not registered, no answer, an error),
 * fall back to the board's own dial tone and codes (true, the default) or play
 * reorder. Board-wide. */
bool          voip_pt_fallback(void);
esp_err_t     voip_pt_set_fallback(bool on);

/* Home-network calls (see voip.c's header comment): call another board's
 * home number at its address, no server involved. */
esp_err_t voip_dial_local(int line, const char *ip, const char *number);
/* The same, to any SIP address on this network: a server or a phone that answers an INVITE without registration
 * (localcall.h). `port` 0 = 5060; `user` is the extension asked for. Needs a home number on the line, like voip_dial_local(). */
esp_err_t voip_dial_target(int line, const char *ip, uint16_t port, const char *user);
/* The number this line answers to on the home network ("" = none). Set by
 * the homecall component; starts the SIP task if it wasn't running. */
void      voip_set_home_number(int line, const char *number);
/* Any line has a home number (so the SIP socket must stay up, and Wi-Fi
 * power-save stay off like it does for a server). */
bool      voip_home_active(void);

/* Answer the currently-ringing inbound call on a line. */
esp_err_t voip_answer(int line);

/* Turn away the call ringing on a line with 486 Busy Here, because the
 * phone is already in use. */
esp_err_t voip_busy(int line);

/* Hang up / cancel any call on a line. */
esp_err_t voip_hangup(int line);

/* Caller ID of the call currently ringing/active on a line, from the
 * inbound INVITE's From header. Valid from VOIP_EV_INCOMING until the call
 * ends; "" outside that window, and voip_peer_name() is "" whenever the
 * caller sent only a bare URI (common -- always fall back to the number).
 * Both return a pointer into internal state, so copy what you need rather
 * than holding it across events. */
const char *voip_peer_name(int line);   /* display name, e.g. "Max Phone" */
const char *voip_peer_number(int line); /* user part of the URI, e.g. "1066" */

/* True if the implementation is a stub (no SIP stack compiled in). */
bool      voip_is_stub(void);

/* Save SIP config to NVS: server host/IP + per-line SIP user/password. Pass
 * NULL for any field to leave it unchanged. Applies at once while the SIP
 * task is running: a line whose user or server changed (or was cleared)
 * unregisters the old account, then registers the new one; a new password
 * re-registers. A first server, on a board that booted without one, waits
 * for a reboot (the SIP task only starts looking for a server at boot). */
esp_err_t voip_set_config(const char *server, const char *user0, const char *pass0,
                          const char *user1, const char *pass1);

/* Master on/off for the whole VoIP subsystem, independent of whether a
 * server/credentials are even configured -- unlike voip_set_config(),
 * which just changes what to register with. Disabled means the SIP task
 * never binds/registers at all: no incoming calls can reach this board
 * (nothing is registered for the server to route to), and voip_dial()
 * keeps returning ESP_ERR_INVALID_STATE exactly as it already does for an
 * unreachable server -- so a 555-xxxx dial while disabled just plays the
 * existing reorder/fast-busy tone (see telephony.c's ACT_VOIP_DIAL
 * handler), nothing new to build there. Turning it off unregisters every
 * line at once; turning it on registers again at once if the board booted
 * with it on, otherwise after a reboot. Defaults true (see voip.c). */
bool      voip_is_enabled(void);

/* True once the configured server's name has been turned into an address on
 * the network the board is on now. False while it's still being looked for
 * (e.g. a ".local" name when away from home); the background task keeps
 * trying, backing off to once a minute. Not the same as registered. */
bool      voip_server_found(void);
esp_err_t voip_set_enabled(bool enabled);

/* Configured SIP server (host or IP), for status display. */
const char *voip_server(void);

/* Configured SIP user/extension for a line ("" if unset/out of range), for
 * pre-filling the web UI's config form. */
const char *voip_user(int line);

/* Configured SIP password for a line. NOT used to pre-fill the settings
 * form (that follows the WiFi form's "blank = leave unchanged" pattern) --
 * only by the Asterisk server-script generator, which has to embed the
 * actual password for the peer it's provisioning. Matches this project's
 * existing "LAN bring-up tool, no auth" security posture (see webui.c). */
const char *voip_pass(int line);

/* Shared "setup" secret, per board: gates off-LAN access to
 * GET /api/prompt_requests and is the --secret gen_prompt.py --sync expects
 * (see that script's --help and webui.c's append_prompt_field()). Not
 * related to the VoIP provisioner, which uses its own enrollment key
 * (voip_prov.h). voip_init() generates a random
 * 10-character default on first boot, so it is never empty after that. Unlike
 * voip_set_config(), nothing caches this at boot, so it applies to the
 * very next request. */
const char *voip_setup_password(void);
esp_err_t   voip_set_setup_password(const char *password);

typedef enum {
    VOIP_PROBE_FREE = 0,  /* server answered 404 -- no endpoint/AOR by that name */
    VOIP_PROBE_TAKEN,     /* server answered something else (2xx/401/403/3xx/...) */
    VOIP_PROBE_UNKNOWN,   /* couldn't resolve the server, or no response at all */
} voip_probe_result_t;

/* Best-effort "is this number already in use on that server" check: fires a
 * standalone SIP OPTIONS at sip:<number>@<server> and classifies the
 * response (see voip.c for why only a clean 404 counts as free). Safe to
 * call before VoIP is configured/running -- uses its own throwaway socket,
 * not the registered lines' state. Blocks up to ~2s. */
esp_err_t voip_probe_number(const char *server, const char *number, voip_probe_result_t *out_result);

#ifdef __cplusplus
}
#endif
