/* localcall.h -- "local call targets": a dial code that calls a SIP address on your own network, with no server in
 * between and nothing leaving the house. For a voice assistant running on a home server (server/ai-phone), a local
 * Asterisk, or any SIP phone that answers an INVITE.
 *
 * Up to LOCALCALL_MAX targets, each a name, an address (IPv4, or a name such as "server.local"), a port, the SIP user
 * to ask for (an extension such as 4000) and a dial code. The call goes out the way a board-to-board call does
 * (voip_dial_target()): no registration, and the audio path, DTMF and hang-up are the ordinary VoIP ones, so a rotary
 * dial or keypad works in the call. The line needs a board-to-board number (boards pick one automatically).
 *
 * The codes are registered with the dial plan (DIALPLAN_OWNER_LOCALCALL) as ACT_LOCAL_CALL, arg = target index.
 * Memory: about 0.4 KB of static RAM; no heap.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LOCALCALL_MAX       4
#define LOCALCALL_PORT_DEFAULT 5060

typedef struct {
    char     name[20];   /* what the card shows and the log says: "Assistant" */
    char     host[40];   /* IPv4 address, or a name ("server.local") */
    uint16_t port;       /* 0 = 5060 */
    char     user[16];   /* the extension asked for: "4000" */
    char     code[12];   /* the dial code, digits only; "" = no code */
} localcall_target_t;

/* ---- the rules, with no ESP-IDF in them (host-tested) ---- */

/* True if the row has nothing in it (an unused slot). */
bool localcall_row_empty(const localcall_target_t *t);
/* Syntax of one row; false with msg ("Row 2: ...") if it can't be used. Empty rows pass. */
bool localcall_check_row(const localcall_target_t *t, int row, char *msg, size_t msg_len);
/* True if `host` is a dotted IPv4 address. */
bool localcall_host_is_ip(const char *host);

/* ---- the board ---- */

void localcall_init(void);                       /* loads the saved targets and registers their dial codes */
bool localcall_get(int i, localcall_target_t *out);   /* false for an empty or out-of-range slot */
/* Replaces all targets (n <= LOCALCALL_MAX; rows with nothing in them are dropped). Checks every row and the dial
 * codes against everything else on the phone, saves, and re-registers the codes. msg says what happened. */
esp_err_t localcall_set(const localcall_target_t *list, size_t n, char *msg, size_t msg_len);
/* The address of target i as dotted text. Names are looked up (".local" names by mDNS) and remembered for 10 minutes;
 * a lookup can block for about a second. */
esp_err_t localcall_resolve(int i, char *ip, size_t ip_len);

#ifdef __cplusplus
}
#endif
