/*
 * payphone.h -- the experimental Payphone features (Settings -> Payphone):
 * settings, the coin counter and the coin log. telephony.c does the calling
 * side (coin required for dial tone, messages after a coin) and feeds each
 * line's audio to the coin tone detector (coin_tone.h).
 *
 * Coins come from the line's coin tones, from the web UI's "simulate a coin"
 * buttons, and from the coin board's switches (coinboard.h).
 *
 * Collect and return: telephony.c keeps the coins dropped since the handset
 * was lifted (the phone's hopper holds them) and calls payphone_relay():
 * collect when a call it placed is answered, return when the handset goes
 * down without one (or, by payphone_cfg_t.coin_mode: hold the coins until hang-up,
 * or collect each as it drops). The coin board, if one is set up, fires its relay.
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* How the firmware collects / returns coins (Settings -> Payphone).
 * See payphone-types.md in the Coin-Return repo for which phones need which method. */
typedef enum {
    PAYPHONE_RELAY_NONE  = 0,   /* just log (no coin control hardware) */
    PAYPHONE_RELAY_TONES = 1,   /* green box tones (2200+2600 Hz) down the line */
    PAYPHONE_RELAY_BOARD = 2,   /* coin board fires the relay electrically */
    PAYPHONE_RELAY_BOTH  = 3,   /* tones AND board */
} payphone_relay_method_t;

/* Spoken prompts (prompts.h), made from text like the operator message. */
#define PAYPHONE_DEPOSIT_CLIP "coin_deposit.wav"   /* "Please deposit..." until there's credit */
#define PAYPHONE_THANKS_CLIP  "coin_thanks.wav"    /* after a coin, unless that coin has its own clip */
/* The default per-coin clips (set on a board that has never saved the Payphone settings). */
#define PAYPHONE_NICKEL_CLIP  "coin_nickel.wav"    /* "Feed me." */
#define PAYPHONE_DIME_CLIP    "coin_dime.wav"      /* "Yum yum." */
#define PAYPHONE_QUARTER_CLIP "coin_quarter.wav"   /* "Thank you." */

#define PAYPHONE_CLIP_MAX 32   /* matches STORAGE_MAX_NAME */
#define PAYPHONE_COINS    3    /* 5, 10, 25 cents */

typedef struct {
    bool     enabled;        /* the whole feature; off = the board behaves as before */
    bool     tone_detect;    /* listen for coin tones on the line */
    bool     coin_required;  /* no calls until the credit reaches price_cents */
    bool     codes_free;     /* the board's own dial codes work without a coin */
    bool     coin_msg;       /* play a message after each coin */
    uint16_t price_cents;    /* what a call costs */
    uint8_t  repeat_s;       /* seconds between "please deposit" messages */
    char     coin_clip[PAYPHONE_COINS][PAYPHONE_CLIP_MAX]; /* per coin; "" = PAYPHONE_THANKS_CLIP */
    /* payphone_coin_mode_t. Last, and in what was padding, so a blob saved before
     * it existed (the same size) still loads, with 0 = the old behaviour. */
    uint8_t  coin_mode;
    /* Appended after coin_mode, so a saved config of the older, shorter layout loads by copying
     * its first PAYPHONE_CFG_V1_SIZE bytes (payphone_init). */
    uint8_t  unanswered_collect;  /* handset down with coins and no answered call: payphone_unanswered_t */
    uint8_t  coin_limit;          /* coins the hopper may hold before they are released at once; 0 = no limit */
    uint8_t  limit_collect;       /* released at the limit: 0 returned, 1 collected */
    /* The phone type (payphone_types.h), appended likewise: 0 = not chosen. */
    uint8_t  housing;             /* pp_housing_t */
    uint8_t  inside;              /* pp_inside_t */
    /* payphone_relay_method_t, appended last so a saved config of the older layout still loads. */
    uint8_t  relay_method;
    /* Which lines are payphones, bit 0 = line 0; appended likewise (an older saved config gets every
     * line, as before). Only used on a two-line board: ask payphone_on_line(). One padding byte follows. */
    uint8_t  line_mask;
} payphone_cfg_t;
#define PAYPHONE_LINES_ALL 0xFF
#define PAYPHONE_COIN_LIMIT_MAX 50

/* What happens to the coins dropped during one pickup (telephony.c). A coin
 * dropped with the handset down is always returned at once. */
typedef enum {
    PAYPHONE_COINS_ON_ANSWER = 0,  /* collected when a call this line placed is answered;
                                    * returned at hang-up if none was */
    PAYPHONE_COINS_AT_HANGUP = 1,  /* held until the handset goes down: collected if a call
                                    * was answered, else returned */
    PAYPHONE_COINS_IMMEDIATE = 2,  /* collected as each coin drops */
} payphone_coin_mode_t;

/* Coins still held when the handset goes down without an answered call (a wrong number, no answer,
 * busy, hung up before dialing...): payphone_cfg_t.unanswered_collect. */
typedef enum {
    PAYPHONE_UNANSWERED_RETURN = 0,   /* returned */
    PAYPHONE_UNANSWERED_COLLECT = 1,  /* collected */
    PAYPHONE_UNANSWERED_CODES = 2,    /* collected if one of the board's paid codes ran this pickup, else returned */
} payphone_unanswered_t;

typedef enum {
    PAYPHONE_SRC_TONE = 0,   /* coin tones on the line */
    PAYPHONE_SRC_SIM,        /* the web UI's simulate buttons */
    PAYPHONE_SRC_BOARD,      /* the coin board's switches */
    PAYPHONE_SRC_BELL,       /* the 3-slot's bell and gong, heard on the line */
} payphone_src_t;

typedef struct {
    uint32_t count[PAYPHONE_COINS];  /* nickels, dimes, quarters */
    uint32_t cents;
} payphone_totals_t;

#define PAYPHONE_LOG_N   40
#define PAYPHONE_MSG_LEN 64

typedef struct {
    time_t  when;            /* wall clock; < 1700000000 = before the clock was set */
    int64_t up_ms;           /* uptime, for entries made before the clock was set */
    int8_t  line;
    char    msg[PAYPHONE_MSG_LEN];
} payphone_log_t;

void payphone_init(void);

/* A copy of the settings; cheap (RAM), safe from any task. */
payphone_cfg_t payphone_cfg(void);
esp_err_t payphone_cfg_set(const payphone_cfg_t *cfg);
bool payphone_enabled(void);
/* The features are on and `line` is a payphone. Anything done for one line asks this;
 * payphone_enabled() is only for whether the feature is on at all. */
bool payphone_on_line(int line);
/* Dial codes that need no coin (Settings -> Dial Codes, when payphone features are on).
 * payphone_code_free(): the code is free (all codes free, or this one ticked).
 * payphone_code_listed(): this one is ticked. Codes are digits, * and #. */
bool payphone_code_free(const char *code);
bool payphone_code_listed(const char *code);
esp_err_t payphone_code_free_set(const char *code, bool is_free);
bool payphone_tones_on(void);        /* enabled and tone_detect */

/* 5 -> 0, 10 -> 1, 25 -> 2; -1 for any other value. */
int payphone_coin_index(int cents);
const char *payphone_src_name(payphone_src_t src);

/* A coin seen: counts it, logs it. */
void payphone_coin_seen(int line, int cents, payphone_src_t src, int credit_after);
void payphone_logf(int line, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Newest first. */
size_t payphone_log_list(payphone_log_t *out, size_t max);
void payphone_log_clear(void);

payphone_totals_t payphone_totals(void);
void payphone_totals_reset(void);

/* ---- collect and return ---- */

typedef enum {
    PAYPHONE_COLLECT = 0,   /* into the coin box */
    PAYPHONE_RETURN  = 1,   /* back to the caller */
} payphone_relay_t;

/* Does the work, from telephony's task: keep it short (queue it). */
typedef void (*payphone_relay_fn)(int line, payphone_relay_t what);
void payphone_set_relay_handler(payphone_relay_fn fn);

/* Called by telephony.c: logs it ("25 c collected: call answered") and passes
 * it to the coin board, if one has registered. */
void payphone_relay(int line, payphone_relay_t what, int cents, const char *why);

/* The line the coin board's switches count coins on (-1: none). Coin tones
 * are ignored on that line, since the switches see the same coins. */
void payphone_set_board_line(int line);
int  payphone_board_line(void);
/* Coin tones are listened for on `line`: a payphone line, tone detection on, and
 * not the coin board's line. */
bool payphone_tones_on_line(int line);
/* ... and it is the 3-slot's bell and gong (coin_bell.h) to listen for, not tones. */
bool payphone_bells(void);

#ifdef __cplusplus
}
#endif
