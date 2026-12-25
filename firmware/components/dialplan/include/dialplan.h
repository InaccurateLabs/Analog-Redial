/*
 * dialplan.h — data-driven dial-code table + matcher.
 *
 * Ported from ../pi_rotary_phone/docs/DIAL_CODES.md. The matcher is
 * prefix-aware: a code fires immediately if no longer code shares its prefix,
 * otherwise it waits for the inter-digit timeout (dialplan_tick).
 *
 * The dialplan is pure logic; the telephony layer turns an action into audio,
 * ringing, calls, etc.
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ACT_NONE = 0,       /* keep collecting (valid prefix, no decision yet) */
    ACT_WRONG_NUMBER,   /* no match possible */
    ACT_OPERATOR_HELP,  /* dial 0 */
    ACT_PLAY_CLIP,      /* filename[] holds the clip to play (see dialplan_clip_entry_t) */
    ACT_RECORD_ARCHIVE, /* dial 211 */
    ACT_RECORD_GREETING, /* dial 999: record this line's answering-machine greeting */
    ACT_CALL_LINE,      /* arg = target line index; effect in arg2 */
    ACT_VOIP_DIAL,      /* number[] is what the SIP server is asked for: the digits
                         * after the SIP prefix (dialplan_sip_prefix()) */
    ACT_BT_DIAL,        /* number[] holds the 10 digits after the 9, placed via the paired phone */
    ACT_SET_MODE,       /* arg = dialplan_mode_change_t */
    ACT_GPIO_OUT,       /* arg = GPIO number, arg2 = seconds high (0 = toggle) */
    ACT_PI_DIGITS,      /* dial 314: read the first 100 decimals of pi aloud */
    ACT_HOME_CALL,      /* number[] is another phone's home-network number (homecall) */
    ACT_TIMER,          /* dial 852: ask how many minutes (1-99), then ring when it's up */
    ACT_ALARM,          /* dial 256 (ALM): ask for a 24-hour time, then ring at that time */
    ACT_WEATHER,        /* dial 1212: read the weather forecast (weather.h) */
    ACT_MESSAGES,       /* dial 674 (MSG): play the answering machine's messages; 1 again, 3 deletes, 5 next */
    ACT_CALLBACK,       /* dial 811: hang up and the phone rings straight back */
    ACT_WIFI_SETUP,     /* dial 888: restart into the Wi-Fi setup network, like holding BOOT */
    ACT_PHRASE,         /* arg = phrase list (phrases.h): plays its next phrase */
    ACT_HUNT,           /* arg = scavenger-hunt clue index (hunt.h) */
    ACT_WIFI_METER,     /* dial 744 (SIG): beeps whose pitch follows the Wi-Fi signal, until hang-up */
    ACT_CLOCK,          /* arg 0: dial 6478 (NIST), the WWV-style time; arg 1: dial 863 (TOD), the telephone clock (timeclock.h) */
    ACT_LOCAL_CALL,     /* arg = local call target (localcall.h): a direct SIP call to an address on this network */
} dialplan_action_kind_t;

typedef enum {
    FX_NORMAL = 0,
    FX_HIGH,
    FX_DALEK,
} voice_effect_t;

typedef enum {
    MODE_READBACK_OFF = 0, /* 921, default */
    MODE_READBACK_ON,      /* 922 */
} dialplan_mode_change_t;

typedef struct {
    dialplan_action_kind_t kind;
    int   arg;          /* effect / target line / station / mode */
    int   arg2;         /* secondary (e.g. call effect) */
    char  number[24];   /* for ACT_VOIP_DIAL / ACT_BT_DIAL */
    char  filename[32]; /* for ACT_PLAY_CLIP -- matches STORAGE_MAX_NAME
                          * (storage.h), duplicated rather than shared since
                          * dialplan doesn't otherwise depend on storage */
} dialplan_action_t;

/* Per-system mode flags (mirrors the Pi runtime flags). Language is NOT
 * here: the phone is set up with a single language at configuration time
 * (see board_language_get/set in board.h), not switched in use -- no 901/902
 * dial codes, no per-line flag. There's no Play/Call-only toggle either --
 * that turned out to be redundant (Play mode already allowed everything
 * Call-only did, just without the restriction) and was removed. */
typedef struct {
    bool readback_digits; /* PlayNumbers */
} dialplan_modes_t;

void dialplan_init(void);
dialplan_modes_t *dialplan_modes(void);
void dialplan_apply_mode(int line, dialplan_mode_change_t change);

/* Web-UI convenience: trigger a 9xx mode-setting dial code by its code
 * string (e.g. "931", "821") instead of dialing it, reusing the same TABLE
 * dialplan_feed() matches against so the web UI can't drift from what
 * dialing the code actually does. Returns false if `code` isn't a mode-
 * setting entry. `line` is unused by any current mode (none are per-line)
 * but kept for API stability if one ever is. */
bool dialplan_set_mode_by_code(const char *code, int line);

/* Per-line digit collector. */
typedef struct {
    char   buf[24];
    size_t len;
} dialplan_collector_t;

void dialplan_collector_reset(dialplan_collector_t *c);

/*
 * Feed one dialed key ('0'-'9', '*', '#'). Returns an action:
 *   kind == ACT_NONE     -> keep collecting (start/continue inter-digit timer)
 * Any other kind is terminal for this dial attempt (reset collector after).
 * '#' ends the number at once, unless it's part of a dial code.
 */
dialplan_action_t dialplan_feed(dialplan_collector_t *c, int line, char digit);

/* False for * or # with nothing dialed yet and no code starting with it: the
 * key means nothing, so it shouldn't even stop the dial tone. */
bool dialplan_key_usable(const dialplan_collector_t *c, char key);

/*
 * Call when the inter-digit timeout expires with a non-empty buffer. Resolves a
 * pending shorter match, or returns ACT_WRONG_NUMBER. ACT_NONE means "still a
 * valid prefix, keep waiting" (caller may extend or eventually give up).
 */
dialplan_action_t dialplan_timeout(dialplan_collector_t *c, int line);

/* Bluetooth dial-out: while on, "9" + 10 digits (like dialing 9 for an
 * outside line on a work phone, e.g. 9-212-555-0123) resolves to ACT_BT_DIAL
 * as soon as the 11th digit arrives (a number after the 9 may start with any digit; one
 * starting 1 takes 11 digits, one starting 0 any length, ended by the inter-digit pause); number[] holds the 10 digits without the
 * 9. The leading 9 is what keeps real numbers from colliding with the short
 * local codes (211 still records a message). While off, a leading 9 is just
 * an unassigned prefix (wrong number). The caller sets this before each
 * dialplan_feed() -- telephony turns it on only for the line the Bluetooth
 * module is wired to, and only while the module is enabled. "9" is reserved:
 * clip codes can never start with it. */
#define DIALPLAN_BT_PREFIX     '9'
#define DIALPLAN_BT_DIGITS     11
void dialplan_set_bt_dialout(bool on);
/* The weather report is set up and turned on (weather.h): its code answers. */
void dialplan_set_weather(bool on);

/* ---- Home-network numbers (homecall component) ----
 * Numbers other Analog Redial phones on the same network answer to, dialled
 * straight (no prefix). This board's own codes win over a clashing number.
 * Set as a whole list whenever discovery changes it. */
#define DIALPLAN_HOME_MAX      16
#define DIALPLAN_HOME_NUM_MAX  12   /* digits + NUL */
void dialplan_set_home_numbers(const char (*numbers)[DIALPLAN_HOME_NUM_MAX], size_t n);
/* This board's own home numbers, so new dial codes can't take them. */
void dialplan_set_own_home_numbers(const char *line0, const char *line1);
/* Why `number` can't be this board's home number, or NULL if it can: it
 * clashes with a dial code this board can use right now (or shares a prefix
 * with one, which would make one of them undiallable), or with the SIP prefix / Bluetooth
 * dialling. A code that was changed no longer counts, nor do the 3xx calls on a
 * one-line board. */
const char *dialplan_home_number_problem(const char *number);

/* The pause after the last digit that ends a number: it resolves a code
 * that a longer one starts with, sends a number of any length, and gives up
 * on one left unfinished. Board-wide, saved; seconds. */
#define DIALPLAN_PAUSE_MIN_S     2
#define DIALPLAN_PAUSE_MAX_S     15
#define DIALPLAN_PAUSE_DEFAULT_S 4
uint8_t   dialplan_pause_s(void);
esp_err_t dialplan_set_pause_s(int seconds);   /* ESP_ERR_INVALID_ARG out of range */
/* The same, in ms, for the inter-digit timer. */
uint32_t dialplan_interdigit_ms(void);
/* How long to wait after the last digit: shorter when the digits already make a whole code. */
uint32_t dialplan_wait_ms(const dialplan_collector_t *c);

/* ---- Calls to the SIP server ----
 * A number that starts with the SIP prefix goes to the server without it
 * (ACT_VOIP_DIAL). With `digits` > 0 it goes as soon as that many follow
 * the prefix (555 + 1005, the default); with 0 it's any length, ended by #
 * or the pause, and may contain *. The prefix can't share a start with any
 * dial code, in either direction. Board-wide, saved. A line whose dialing
 * mode sends every number to the server (telephony) doesn't use it. */
#define DIALPLAN_SIP_PREFIX_MAX     7
#define DIALPLAN_SIP_PREFIX_DEFAULT "555"
#define DIALPLAN_SIP_DIGITS_MAX     12
const char *dialplan_sip_prefix(void);
uint8_t     dialplan_sip_digits(void);
/* Why `prefix` can't be the SIP prefix, in words, or NULL if it can. A
 * one-digit prefix can't be 0 (operator) or 6-9 (kept for the system:
 * board-to-board numbers, settings codes, Bluetooth dial-out). */
const char *dialplan_sip_prefix_problem(const char *prefix);

/* ESP_ERR_INVALID_ARG for a prefix dialplan_sip_prefix_problem() refuses or
 * digits over DIALPLAN_SIP_DIGITS_MAX. */
esp_err_t   dialplan_sip_set(const char *prefix, int digits);

/* After a code was refused as a conflict (ESP_ERR_INVALID_STATE from the
 * dialplan_*_set and _check calls): what it ran into, e.g. "dial code 1212
 * (Weather report)". "" when the last check found nothing. Web server task
 * only: the next check overwrites it. */
const char *dialplan_conflict_text(void);

/* ---- Introspection (web UI / bring-up) ----
 * Reflects the same table dialplan_feed()/dialplan_timeout() actually match
 * against -- there is no separate hand-maintained copy of this list, so it
 * can't drift out of sync with what the phone really does. */
/* What a built-in code is for, so the web UI's dial guide can group by
 * function instead of by number (the numbers can be changed). */
typedef enum {
    DIALPLAN_GROUP_CALLS = 0,   /* calls to the other line */
    DIALPLAN_GROUP_MESSAGES,    /* operator, leave a message, the greeting */
    DIALPLAN_GROUP_CLIPS,       /* plays audio: pi, and anything like it */
    DIALPLAN_GROUP_SETTINGS,    /* changes a setting */
} dialplan_group_t;

typedef struct {
    const char *code;          /* what to dial now (may have been changed) */
    const char *default_code;  /* the code it ships with: a stable name for it */
    const char *desc;
    bool        implemented; /* false = telephony.c currently just logs a
                               * "(TODO)" and plays a confirm tone for this */
    dialplan_group_t group;
} dialplan_entry_info_t;

/* Fills `out` (definition order), returns the number of entries written
 * (<= max). */
size_t dialplan_list(dialplan_entry_info_t *out, size_t max);

/* Every built-in code, including ones this board can't use right now (the
 * 3xx calls on a one-line board): `available` says which. */
typedef struct {
    dialplan_entry_info_t info;
    bool available;
} dialplan_fixed_info_t;
size_t dialplan_list_fixed(dialplan_fixed_info_t *out, size_t max);

/* Changes the code a built-in function answers to, named by its default code.
 * new_code "" (or the default itself) puts it back. ESP_ERR_NOT_FOUND (no
 * such built-in), ESP_ERR_INVALID_ARG (not 2-10 digits), ESP_ERR_INVALID_STATE
 * (conflicts with another code). Saved; takes effect at once. */
esp_err_t dialplan_fixed_set_code(const char *default_code, const char *new_code);

/* ---- Clip dial codes (Settings -> Dial Codes) ----
 * A single mutable code<->filename lookup table, covering both the "silly
 * audio" clips (burp, ring of fire, ...) and anything a user adds later --
 * there's no longer a fixed compile-time table for the former or a separate
 * additive-only table for the latter, since both are the same feature: a
 * dial code that plays a specific WAV. `builtin` rows are seeded once (see
 * dialplan.c) from the clips this project ships default codes/descriptions
 * for; their `code` and `filename` are both still freely editable at
 * runtime, they just can't be deleted outright (dialplan_clip_remove()
 * rejects that). Persisted to NVS. `filename` isn't checked against the
 * storage component here (dialplan doesn't depend on it) -- if the file
 * doesn't exist yet when the code is dialed, telephony.c falls back to a
 * confirm tone, same as any other missing clip. Operator help (dial 0) is
 * NOT part of this table -- it's a fixed TABLE[] entry with a hardcoded
 * "operator.wav" filename, replaced from its own Settings -> Operator tab. */
/* Longest dial code a user can add (a full phone number: 8675309, or ten
 * digits with an area code). code[12] holds it and the NUL. */
#define DIALPLAN_CODE_MAX_DIGITS 10

/* Removes the separators people type in a number (spaces, dashes, dots and
 * parentheses) in place, so "(867) 530-9" and "8675309" are the same code. */
void dialplan_code_normalize(char *code);

#define DIALPLAN_MAX_CLIP_ENTRIES 24 /* 2 builtins + headroom for user-added */

typedef struct {
    char code[12];     /* 2-10 digits */
    char filename[32]; /* matches STORAGE_MAX_NAME, see dialplan_action_t */
    char desc[64];
    bool builtin;      /* seeded default -- recodable/re-uploadable, not deletable */
} dialplan_clip_entry_t;

/*
 *   ESP_OK
 *   ESP_ERR_INVALID_ARG    -- code isn't 2-10 digits, or filename is empty
 *   ESP_ERR_INVALID_STATE  -- code conflicts (exact match or a prefix
 *                             relationship, either direction) with the fixed
 *                             table, another clip entry, or the SIP
 *                             prefix
 *   ESP_ERR_NO_MEM         -- DIALPLAN_MAX_CLIP_ENTRIES already used
 */
/* What dialplan_clip_add() would say about `code`, without adding it:
 * ESP_ERR_INVALID_ARG (not 2-10 digits), ESP_ERR_INVALID_STATE (conflicts with
 * an existing code), ESP_ERR_NO_MEM (table full), or ESP_OK. Lets an upload
 * be refused before its audio is written anywhere. */
esp_err_t dialplan_clip_check_new(const char *code);
esp_err_t dialplan_clip_add(const char *code, const char *filename, const char *desc);
/*
 *   ESP_ERR_NOT_FOUND      -- no entry has old_code
 *   ESP_ERR_INVALID_ARG    -- new_code isn't 2-10 digits
 *   ESP_ERR_INVALID_STATE  -- new_code conflicts with something else (not
 *                             counting the entry being renamed)
 */
esp_err_t dialplan_clip_set_code(const char *old_code, const char *new_code);
/* Relabels an existing code -- e.g. after repurposing a builtin slot for
 * different audio (see dialplan_defaults.h's dial-up-modem comment): the
 * label is a "seeded once" copy from CLIP_DEFAULTS like everything else in
 * this table, so an already-provisioned board doesn't pick up a source
 * change on its own; this is how to fix it up by hand instead of only on a
 * fresh board. Works on builtin entries too, same as set_code/
 * set_filename above -- only dialplan_clip_remove() singles builtins out.
 * ESP_ERR_NOT_FOUND if code is unknown. */
esp_err_t dialplan_clip_set_desc(const char *code, const char *desc);
/* Points a code at a different file in storage (ESP_ERR_NOT_FOUND: no such
 * code; ESP_ERR_INVALID_ARG: empty or too long). Doesn't check the file
 * exists: a missing clip plays the confirmation tone, as everywhere. */
esp_err_t dialplan_clip_set_filename(const char *code, const char *filename);
/* Looks up a single entry's current filename by code, without needing to
 * pull the whole table into a caller-provided array first (keeps callers
 * from needing a DIALPLAN_MAX_CLIP_ENTRIES-sized local just to find one
 * entry). ESP_ERR_NOT_FOUND if code is unknown. */
esp_err_t dialplan_clip_get_filename(const char *code, char *out, size_t out_len);
/* ESP_ERR_INVALID_STATE if the entry is builtin (not deletable, only
 * recodable/re-uploadable); ESP_ERR_NOT_FOUND if code is unknown. */
esp_err_t dialplan_clip_remove(const char *code);
/* Fills `out`, returns the number of entries written (<= max). */
size_t    dialplan_list_clip_entries(dialplan_clip_entry_t *out, size_t max);

/* ---- Codes owned by other components (phrase lists, the scavenger hunt) ----
 * Each owner hands over its whole list whenever it changes; an empty list
 * removes its codes. They share the code space with everything else (same
 * prefix rules), and are matched before the built-in table, so the hunt's
 * start clue can take over 0 (the operator) while the hunt is on. */
#define DIALPLAN_OWNER_PHRASES 0
#define DIALPLAN_OWNER_HUNT    1
#define DIALPLAN_OWNER_LOCALCALL 2
#define DIALPLAN_OWNERS        3
#define DIALPLAN_EXTRA_MAX     48

typedef struct {
    char                   code[12];
    dialplan_action_kind_t kind;
    int                    arg;
} dialplan_extra_t;

void dialplan_set_extras(int owner, const dialplan_extra_t *list, size_t n);
/* Why `code` can't be one of `owner`'s codes, or NULL if it can. Doesn't
 * compare against the owner's own codes: the owner checks its list itself.
 * The hunt may use "0". */
const char *dialplan_code_problem(const char *code, int owner);

/* ---- Pin dial codes (Settings -> Dial Codes -> Pin outputs) ----
 * A code that drives one of a one-line board's spare GPIOs high for a few
 * seconds, or toggles it. Only live while the board is set to one line and no
 * microSD (the pins are free then): otherwise the code is ignored, as if it
 * weren't there. The pin itself is driven by the auxpins component; this
 * table is just code -> (gpio, secs). Shares the code space with everything
 * else: the same prefix/conflict rules as clip codes apply in both
 * directions. Persisted to NVS. */
#define DIALPLAN_MAX_PIN_ACTIONS 8
/* gpio value of a Home Assistant code: no pin, the dial event is the action.
 * Live on every board, unlike pin codes. */
#define DIALPLAN_PIN_NONE 0xFF

typedef struct {
    char     code[12];  /* 2-10 digits */
    uint8_t  gpio;
    uint16_t secs;      /* 0 = toggle on each dial */
    char     desc[40];
} dialplan_pin_entry_t;

/* ESP_OK; ESP_ERR_INVALID_ARG (not 2-10 digits); ESP_ERR_INVALID_STATE
 * (conflicts with an existing code); ESP_ERR_NO_MEM (table full). */
esp_err_t dialplan_pin_check_new(const char *code);
/* Adds the code, or replaces its pin/secs/desc if it already is a pin code.
 * Same errors as the check above, plus ESP_ERR_INVALID_ARG for secs > 3600. */
esp_err_t dialplan_pin_set(const char *code, int gpio, int secs, const char *desc);
esp_err_t dialplan_pin_remove(const char *code);   /* ESP_ERR_NOT_FOUND if unknown */
size_t    dialplan_list_pin_entries(dialplan_pin_entry_t *out, size_t max);
/* True while pin codes that drive a pin are live (one line, no microSD; on v6
 * always, its pins being J10's). */
bool      dialplan_pins_active(void);

#ifdef __cplusplus
}
#endif
