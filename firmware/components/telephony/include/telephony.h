/*
 * telephony.h — per-line call state machine.
 *
 * Consumes AG1170 hook/pulse events and DTMF digits, drives call-progress
 * tones, ringing, local inter-line bridging, and (via the voip seam) SIP calls.
 *
 * Start it after audio_init(), es8388_init(), ag1170_init(), dialplan_init(),
 * voip_init(). telephony_start() registers the AG1170 callback and DTMF taps
 * and spawns the FSM task.
 */
#pragma once

#include "dtmf_test.h"
#include "pulse_test.h"
#include "payphone.h"
#include "board.h"
#include "esp_err.h"
#include <stdint.h>
#include <time.h>
#include <stdbool.h>
#include <stddef.h>

/* The wrong-number message ("We're sorry, the number you dialed ..."): its text is edited on the
 * Dial Codes tab, and a copy made from the default text is built into every image. It plays after
 * the intercept tone (tones.h) when a dialed number can't be completed. */
#define WRONG_NUMBER_CLIP "wrong_number.wav"
#define WRONG_NUMBER_DEFAULT_TEXT \
    "We're sorry. The number you dialed is not in service. Please hang up and try again."

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TEL_IDLE = 0,   /* on-hook */
    TEL_DIALTONE,   /* off-hook, dial tone */
    TEL_DIALING,    /* collecting digits */
    TEL_RINGBACK,   /* we placed a call, hearing ringback */
    TEL_RINGING,    /* our phone is being rung (incoming) */
    TEL_INCALL,     /* connected (local bridge or VoIP) */
    TEL_BUSY,       /* busy tone */
    TEL_REORDER,    /* reorder / wrong-number tone */
    TEL_PLAYING,    /* playing a prompt/clip (operator help, fun clips, ...) */
    TEL_RECORDING,  /* capturing audio -- 211 archive, a 212 greeting
                     * recording, or an answering machine's caller message;
                     * see telephony.c's rec_purpose_t (private) for which */
    TEL_OFFHOOK_ALERT, /* left off-hook on dial tone too long -- loud ROH tone
                        * until the handset goes back on-hook (board.h's
                        * board_offhook_alert_get() configures the delay) */
    TEL_PLAYING_RECORD_PROMPT, /* playing a "leave a message"-style clip
                                * before the beep -- 211's RECORD_PROMPT_NAME,
                                * or an answering machine's own greeting -- a
                                * distinct state from TEL_PLAYING so
                                * IN_CLIP_DONE knows to continue into the beep
                                * rather than just returning to dial tone */
    TEL_RECORD_BEEP,           /* beep tone playing, recording starts
                                * when it finishes */
    TEL_TIMER_ENTRY,           /* dial 852: asking how many minutes (up to 2 digits) */
    TEL_BT_PASSTHROUGH,        /* off-hook while the Bluetooth companion
                                * (bt_companion.c) owns this line's audio --
                                * silent, no dial tone, no digit collection,
                                * no inter-digit timeout. See on_offhook()'s
                                * bt_companion_enabled() check: this line's
                                * Vin/Vout are physically shared with the
                                * companion's GPIO25/34, so normal telephony
                                * tones would electrically fight the
                                * Bluetooth audio on the same node. */
    TEL_COIN_WAIT,             /* Payphone tab, coin required: no dial tone yet,
                                * the "please deposit" message repeats until the
                                * credit covers a call (payphone.h) */
    TEL_PT_CONNECTING,         /* SIP pass-through line, just picked up: the
                                * dial-tone call to the server is being placed.
                                * Local dial tone plays meanwhile and dialed
                                * digits are held until it answers (voip.h's
                                * voip_pt_get()). */
} tel_state_t;

/* 211's optional spoken prompt ("record your message after the beep...").
 * Well-known name, like operator.wav -- prompts.h tracks the desired text
 * for it under this exact filename, gen_prompt.py --sync generates and
 * uploads it here, and telephony.c plays it (if present) before the beep.
 * No prompt configured is a normal, silent-but-working state: falls
 * straight through to the beep. */
#define RECORD_PROMPT_NAME "record_prompt.wav"

/* Dial 846 plays this ("How many minutes for the timer?") before waiting for
 * up to two digits. Missing: a short beep stands in for it. */
#define TIMER_PROMPT_NAME "timer_prompt.wav"

/* Dial 674 plays the answering machine's messages, oldest first. After each one
 * the menu clip says what the keys do (1 again, 3 delete, 5 next); the "last"
 * menu leaves out "next". Moving on (3 or 5) says MSG_NEXT_NAME first. With no
 * message left the board says MSG_NONE_NAME. */
#define MSG_NEXT_NAME      "msg_next.wav"        /* "Next message." */
#define MSG_NONE_NAME      "msg_none.wav"        /* "You have no new messages." */
#define MSG_MENU_NAME      "msg_menu.wav"
#define MSG_MENU_LAST_NAME "msg_menu_last.wav"
/* Played when someone answers the ringing timer ("Your timer is done."), or
 * right away if the handset is already up. Missing: a short beep. */
#define TIMER_DONE_NAME   "timer_done.wav"

/* Dial 256 (ALM): "What time should the alarm ring?..." before the four digits
 * (hours, minutes, 24 hour clock), and "This is your alarm." when it's answered. */
#define ALARM_PROMPT_NAME "alarm_prompt.wav"
#define ALARM_DONE_NAME   "alarm_done.wav"

/* Answering machine's own greeting for `line`, recorded via dial code 999
 * (fixed filename -- re-recording overwrites it directly, reviewed via the
 * web UI's playback, not a phone-side confirm loop). Not present is a
 * normal, working state: auto_answer() (telephony.c) falls straight through
 * to the beep, same fallback as 211's own missing-prompt case. */
/* Shared default answering-machine greeting, used by any line without its
 * own recording. Built into the firmware (firmware/assets/, "Leave a
 * message after the beep.") and overridden by a same-named upload -- e.g.
 * text-to-speech generated from the web UI's greeting text. */
#define AM_DEFAULT_GREETING_NAME "am_greeting.wav"

void telephony_am_greeting_name(char *out, size_t len, int line);

esp_err_t telephony_start(void);

/* In-call voice effect keys: during any call (two phones on this board or a
 * VoIP call), pressing or dialling an effect's key switches to it. Defaults
 * are the effect's own number (voice_fx_t): 0 normal, 1 Dalek, 2 chipmunk,
 * 5 robot, 6 tremolo. Changeable in the web UI; saved on the board. */
#define TEL_FX_KEYED 5
typedef struct {
    int  fx;          /* voice_fx_t */
    char key, def;    /* current key and default ('0'-'9', '*', '#') */
} telephony_fx_key_t;
/* Fills out[TEL_FX_KEYED], in the order normal, chipmunk, robot, Dalek, tremolo. */
void      telephony_fx_keys(telephony_fx_key_t *out);
char      telephony_fx_key(int fx);   /* '\0' if fx has no key */
/* key '\0' puts the default back. ESP_ERR_INVALID_ARG: not 0-9, * or #, or
 * not a keyed effect. ESP_ERR_INVALID_STATE: another effect has that key. */
esp_err_t telephony_fx_key_set(int fx, char key);
/* Warns (log) about any dial code whose audio file is missing. Call once storage is up. */
void telephony_check_clip_files(void);
/* Warns (log) about any dial code whose audio file is missing. Call once storage is up. */
void telephony_check_clip_files(void);

/* No phone in use. A line left off hook and sounding its off-hook tone (a handset someone forgot) counts as free. */
bool telephony_lines_free(void);
bool telephony_in_use(void);   /* the opposite, as a hook for components that can't depend on this one */
/* Safe to restart the board now: no phone in use, and no kitchen timer or scavenger hunt ring-back
 * waiting (those are only in RAM; alarms are saved and survive a restart). */
bool telephony_restart_ok(void);

/* Counts the phone logic's loops (one every 10 ms): the watchdog restarts the
 * board if it stops moving. 0 until the logic has started. */
uint32_t telephony_heartbeat(void);

/* Inspection (for web UI / bring-up). */
tel_state_t telephony_state(int line);
const char *telephony_state_name(tel_state_t s);
const char *telephony_last_number(int line);
/* SIP pass-through: how the line's last server dial-tone call went, for the
 * VOIP settings card ("Server dial tone OK", or what sent it to fallback).
 * "" before the first one. */
const char *telephony_pt_status(int line);
/* Caller ID of the most recent inbound VoIP call on `line` (kept after that
 * call ends, so "who last called" survives hangup). Name is "" when the
 * caller sent only a bare SIP URI -- display the number in that case. */
const char *telephony_caller_name(int line);
const char *telephony_caller_number(int line);
/* Most recently detected DTMF key on `line` ('0'-'9','*','#','A'-'D'), 0 if
 * none yet. *at_us is the esp_timer_get_time() timestamp of that detection
 * (undefined if the return value is 0). The detector runs continuously
 * (independent of dial state), so this reflects live touch-tone dialing --
 * see bringup's `tonemon`. */
char telephony_last_dtmf(int line, int64_t *at_us);

/* Payphone (payphone.h): a coin arriving on `line` from anything but the line's
 * own coin tones: the web UI's simulate buttons (PAYPHONE_SRC_SIM), the coin
 * board (PAYPHONE_SRC_BOARD). 1-100 cents. Safe from any task.
 * ESP_ERR_INVALID_STATE when the payphone features are off. */
esp_err_t telephony_coin_inject(int line, int cents, payphone_src_t src);
/* The credit on `line` now, in cents (it's cleared when the handset goes down). */
int telephony_credit(int line);

/* Bring-up escape hatch: cancel any pending transient-tone auto-return and
 * immediately drop the line to dial tone (if off-hook) or idle (if
 * on-hook), instead of waiting out a reorder/confirm tone's timer. */
void telephony_force_recover(int line);

/* Bring-up: while true, completed digits (pulse or DTMF) are dropped before
 * they reach the dial plan -- no dialplan_feed(), no tone/state change. For
 * pulsemon/tonemon, which read the raw pulse counter / DTMF detector
 * directly and are otherwise "non-invasive": without this, the phone still
 * treats what you dial as a real number underneath the monitor (wrong
 * number, hangup, etc.), which is confusing during a timing test. Off by
 * default; bringup toggles it around a monitor command's run. */
void telephony_set_monitor_suppress(bool on);

/* Rings a line's bell for `secs` (1-15) seconds, like a doorbell: for the
 * web UI's test ring and Home Assistant. Refused (ESP_ERR_INVALID_STATE) if
 * the line isn't idle and on-hook, and, when respect_quiet is set, during
 * quiet hours (ESP_ERR_NOT_ALLOWED). Each line has its own timer, and the
 * timer leaves the bell alone if a real call has started ringing meanwhile.
 * Lifting the handset stops the bell at once (the SLIC's ring trip). */
esp_err_t telephony_bell(int line, int secs, bool respect_quiet);
/* Rings a pattern once (count bursts of on_ms, off_ms apart), refused as
 * telephony_bell() is. How long it rings in ms: telephony_ring_pattern_ms(). */
esp_err_t telephony_bell_pattern(int line, board_ring_pattern_t p, bool respect_quiet);

/* Rings `line` after delay_s (counted from when its handset is next down, if
 * it's up now) for a few rounds, and plays `clip` ("" = nothing, just dial
 * tone) to whoever answers. The ring-back code (811) and the scavenger hunt
 * use it. `repeat`: after the clip, wait a few seconds for a 2 that plays it
 * again (scavenger hunt clues). Safe from any task. */
void telephony_ring_clip(int line, const char *clip, int delay_s, bool repeat, int rings, int step);

/* The spoken message 888 plays before restarting into Wi-Fi setup. */
#define WIFI_SETUP_CLIP "wifi_setup.wav"
uint32_t  telephony_ring_pattern_ms(board_ring_pattern_t p);

/* Ring frequency test, for finding a party-line ringer's tuning. hz 0 steps
 * through telephony_ring_test_freqs() (3 s ringing, 2 s pause each); any other
 * value in that range rings just that frequency for 5 s. Refused
 * (ESP_ERR_INVALID_STATE) if the line isn't idle and on-hook; lifting the
 * handset or an incoming call ends it. */
esp_err_t telephony_ring_test_start(int line, int hz);
void telephony_ring_test_stop(void);
typedef struct {
    bool active;
    bool ringing; /* false during the pause between steps */
    bool sweep;
    int  hz;
    int  step;    /* 1-based, while sweeping */
    int  steps;
} telephony_ring_test_status_t;
telephony_ring_test_status_t telephony_ring_test_status(void);
int telephony_ring_test_freqs(const uint8_t **list);

/* Touch-tone test: one at a time, on a line sitting on dial tone. Silences the
 * dial tone and keeps that line's digits from the dial plan while it guides the
 * user through each key (see dtmf_test.h). Hanging up or dialing ends it. When
 * it finishes it analyzes the tones and writes a report file. */
typedef enum {
    TEL_DTMF_TEST_IDLE = 0,
    TEL_DTMF_TEST_RUNNING,
    TEL_DTMF_TEST_ANALYZING,
    TEL_DTMF_TEST_DONE,
    TEL_DTMF_TEST_STOPPED,
} telephony_dtmf_test_state_t;

typedef struct {
    telephony_dtmf_test_state_t state;
    int  line;
    char key;
    int  idx, total;
    dtmf_test_phase_t phase;
    bool report_saved;
} telephony_dtmf_test_status_t;

/* ESP_ERR_INVALID_STATE if the line isn't on dial tone or a test is running. */
esp_err_t telephony_dtmf_test_start(int line);
void telephony_dtmf_test_skip(void);
void telephony_dtmf_test_stop(void);
telephony_dtmf_test_status_t telephony_dtmf_test_status(void);
/* NULL until a test has finished. */
const dtmf_test_result_t *telephony_dtmf_test_result(void);
const char *telephony_dtmf_test_report_name(void);

/* Rotary dial test: one at a time, on a line sitting on dial tone. Silences the
 * dial tone and keeps that line's digits from the dial plan while the user
 * dials each digit asked for (see pulse_test.h). Hanging up ends it. */
typedef enum {
    TEL_PULSE_TEST_IDLE = 0,
    TEL_PULSE_TEST_RUNNING,
    TEL_PULSE_TEST_DONE,
    TEL_PULSE_TEST_STOPPED,
} telephony_pulse_test_state_t;

typedef struct {
    telephony_pulse_test_state_t state;
    int line;
    int digit;       /* the digit to dial now */
    int idx, total;
} telephony_pulse_test_status_t;

/* ESP_ERR_INVALID_STATE if the line isn't on dial tone or a test is running. */
esp_err_t telephony_pulse_test_start(int line);
void telephony_pulse_test_skip(void);
void telephony_pulse_test_stop(void);
telephony_pulse_test_status_t telephony_pulse_test_status(void);
/* NULL until a test has finished. */
const pulse_test_result_t *telephony_pulse_test_result(void);
/* Saves and applies a line's dial pulse limits; NULL goes back to the standard ones. */
esp_err_t telephony_pulse_timing_set(int line, const pulse_timing_t *t);

/* The line's touch-tone limits. _set saves and applies; NULL goes back to the standard ones. */
dtmf_tuning_t telephony_dtmf_tuning(int line);
esp_err_t telephony_dtmf_tuning_set(int line, const dtmf_tuning_t *t);

/* Puts dial tone back on a line that is still sitting on it, after something
 * (the echo measurement) silenced it. Does nothing in any other state. */
void telephony_resume_dialtone(int line);

/* When `line`'s alarm will ring (seconds since 1970, local clock), 0 = none set. */
time_t telephony_alarm_get(int line);

/* Messages (dial 211 and answering-machine recordings) saved since someone
 * last looked at the Recordings page or called telephony_messages_seen().
 * Kept across restarts. */
int  telephony_new_messages(void);
void telephony_messages_seen(void);

/* ---- Test/verification hooks (host-driven DVT harness) ----
 * Injection is gated behind test mode so it can never fire in normal
 * operation. Lets an automated harness simulate a handset: off-hook,
 * hang-up, and rotary/DTMF digits, without physically dialing. In test mode
 * the injected hook state replaces the real SLIC's: the real handset and
 * dial are ignored (a line whose handset is up hangs up when test mode
 * starts, and every line follows its real handset again when it ends), so
 * the FSM behaves exactly as it would with a real handset (e.g. returning
 * to dial tone after a clip finishes only while "off-hook"). */
void      telephony_test_set_enabled(bool on);
bool      telephony_test_enabled(void);
/* ESP_ERR_INVALID_STATE if test mode is off; ESP_ERR_INVALID_ARG for a bad
 * line or (for digit) a non-'0'-'9' character. */
esp_err_t telephony_test_hook(int line, bool offhook);
esp_err_t telephony_test_digit(int line, char digit);

#ifdef __cplusplus
}
#endif
