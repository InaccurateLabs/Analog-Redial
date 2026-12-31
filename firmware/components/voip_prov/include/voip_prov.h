#pragma once

/* Client for the Analog Redial VoIP provisioner (server/voip-provisioner/):
 * claims a phone number on a provisioner-managed Asterisk and saves the SIP
 * credentials it hands back into the normal VoIP config.
 *
 * Every request is signed with HMAC-SHA256 -- first with the enrollment key
 * the user enters, then with the per-board token the provisioner issues on
 * the first successful registration -- so neither secret crosses the
 * network. The URL may be http:// (LAN) or https:// (internet; certificates
 * checked against the built-in root bundle). */

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VOIP_PROV_MSG_LEN 160

/* Saved provisioner base URL, e.g. "http://pbx.local:8077" ("" if unset). */
const char *voip_prov_url(void);
esp_err_t   voip_prov_set_url(const char *url);

/* Enrollment key, "<id>.<secret>" as printed by the provisioner's add-key.
 * Never readable back -- only whether one is saved. */
bool        voip_prov_has_key(void);
esp_err_t   voip_prov_set_key(const char *key);

/* True once the provisioner has issued this board its own token. */
bool        voip_prov_enrolled(void);

/* The range of numbers this board's key may register, as last reported by
 * the provisioner. False if it hasn't been heard yet. */
bool        voip_prov_number_range(int *min, int *max);

/* Asks the provisioner for the key's number range (saved for
 * voip_prov_number_range()). Blocks for one or two round trips. */
esp_err_t   voip_prov_refresh(char *msg, size_t msg_len);

/* Looks for a provisioner advertising _redial-prov._tcp on the LAN and
 * writes its URL into url. Blocks up to ~3 s. */
esp_err_t   voip_prov_discover(char *url, size_t url_len, char *name, size_t name_len);

/* Each of these blocks for one or two HTTP round trips (a few seconds at
 * most) and writes a one-line, user-readable outcome into msg either way. */
esp_err_t   voip_prov_check(const char *number, bool *available, char *msg, size_t msg_len);

/* Claims number for line (0 or 1) and saves the returned server + SIP
 * credentials with voip_set_config(). Like that call, the new account is
 * used from the next reboot. */
esp_err_t   voip_prov_register(int line, const char *number, char *msg, size_t msg_len);

/* Gives line's number back and clears that line's SIP credentials. */
esp_err_t   voip_prov_release(int line, char *msg, size_t msg_len);

/* Whether the provisioner offers text-to-speech: -1 not known yet (nothing
 * asked since boot), 0 no, 1 yes. Learned from every request's info call. */
/* Tells the provisioner this board's current address, so an internet server
 * lets it through its firewall (POST /api/v1/hello). voip_prov_start() sends
 * it on its own: once after Wi-Fi connects, daily, and when a line stops
 * registering. voip_prov_hello_status() is the last result ("" = none yet). */
/* Circles (servers with circles on): who this board can call. refresh fetches
 * the list into a small file; load returns that file's JSON (malloc'd, caller
 * frees; NULL if none): {"h":[member],"c":[{"id","name","m":[member]}]},
 * member = {"n": board name, "num": [numbers], "me": true for this board,
 * "lb": {number: line name} if any, "l": listed (this board's entry in a circle only)}.
 * voip_prov_circle(): action "create" (arg = name), "invite" or "leave"
 * (arg = circle id), "join" (arg = invite code), "member" (whether the others
 * see this board, arg = "<circle id>|<1 listed, 0 not>"); refreshes the list after a
 * change. An invite's code lands in `code`, and msg says what happened. */
/* An invite code from a /join link (setup by QR code): kept until the next
 * successful Register, which then joins that circle. "" clears it. */
esp_err_t   voip_prov_set_pending_code(const char *code);

/* Each line's name ("Max"), shown to the household and circles next to its
 * number and used as caller ID. set saves it, and when the board is enrolled
 * and has_number, sends it to the server at once (no restart); Register always
 * sends it too. Letters, digits, spaces and ' & . , ( ) _ - only. */
#define VOIP_PROV_LABEL_LEN 25
const char *voip_prov_line_label(int line);
esp_err_t   voip_prov_set_label(int line, const char *label, bool has_number, char *msg, size_t msg_len);
const char *voip_prov_pending_code(void);

esp_err_t   voip_prov_circles_refresh(char *msg, size_t msg_len);
char       *voip_prov_circles_load(void);
esp_err_t   voip_prov_circle(const char *action, const char *arg, char *code, size_t code_len,
                             char *msg, size_t msg_len);
esp_err_t   voip_prov_hello(char *msg, size_t msg_len);
void        voip_prov_start(void);
const char *voip_prov_hello_status(void);

/* Lets the web page be stopped while the check-in's TLS handshake runs (the web UI sets these). */
void voip_prov_set_web_hooks(bool (*pause)(void), bool (*resume)(void));
/* Says whether a phone is in use: the check-in waits until none is. */
void voip_prov_set_busy_hook(bool (*busy)(void));

int         voip_prov_tts_state(void);
/* Has the server speak `text` (already expanded, e.g. {{boardname}}) and saves
 * the WAV it returns into local storage as `name`, streamed in small chunks.
 * msg says what happened, for people. */
esp_err_t   voip_prov_tts(const char *text, const char *name, char *msg, size_t msg_len);
/* One unsigned GET /api/v1/info: whether the server offers TTS and in which voice
 * (voip_prov_tts_state/_voice). Lighter than voip_prov_refresh(): one TLS handshake. */
esp_err_t   voip_prov_tts_probe(char *msg, size_t msg_len);
/* Bytes of the clip voip_prov_tts() is downloading now, and its size (0 until known). */
void        voip_prov_tts_progress(size_t *saved, size_t *total);
/* The voice the server last reported ("" if not known yet or no TTS). */
const char *voip_prov_tts_voice(void);
/* The tag the server writes into a WAV it renders (a LIST/INFO ICMT chunk):
 * "redial-tts voice=<voice> text=<16 hex digits of SHA-256(text)>", text with its
 * whitespace collapsed. A stored file whose tag matches needs no new render. */
void        voip_prov_tts_tag(const char *voice, const char *text, char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
