/* hunt.h -- the scavenger hunt (Settings -> Games).
 *
 * A list of clues. Each clue is a text (spoken by the provisioner's
 * text-to-speech, stored as hunt_<id>.wav) and two optional fields:
 *   - code: the number to dial to hear it, usually the answer to the clue
 *     before (the year Elvis died). The first clue can use 0, taking over the
 *     operator while the hunt is on.
 *   - ring: after this clue plays, ring this phone (another board's
 *     board-to-board number, or one of this board's own lines) after
 *     ring_delay_s, and whoever answers hears the NEXT clue in the list. A
 *     clue reached that way needs no code (but may have one, as a fallback
 *     if nobody gets to the phone in time).
 *
 * Progress is the furthest clue heard. With in_order on, a clue's code only
 * works once the clue before it has been heard (earlier clues can always be
 * heard again). After timeout_h hours without a new clue the hunt starts
 * over. A wrong number while the hunt is on can play its own "try again"
 * message. The board's other dial codes keep working throughout (only 0, if
 * the first clue takes it, changes while the hunt is on).
 *
 * Repeats: with repeat_offer on, each clue's audio ends with the repeat
 * sentence ("To hear that again, dial 2."), and after a clue the phone waits
 * a few seconds for a 2 (telephony.c) before dial tone. replay_code, if set,
 * plays the last clue heard on this board again at any time.
 *
 * Ringing another board: this board sends that board POST /hunt_ring
 * (n = number, d = delay, t = one-time token, s = the clip's size); that board fetches the clue's
 * audio from this one (GET /hunt_audio?t=token), rings, and plays it when
 * answered. Trust is the local network, as for board-to-board calls.
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HUNT_CLUES_MAX  30
#define HUNT_TEXT_MAX   240
#define HUNT_RX_CLIP    "hunt_rx.wav"   /* a clue fetched from another board */

typedef struct {
    bool     enabled;
    bool     in_order;
    uint16_t timeout_h;      /* 0 = never start over by itself */
    uint16_t ring_delay_s;   /* before a "ring" clue's phone rings */
    bool     repeat_offer;   /* each clue ends with the repeat sentence; 2 replays it */
    char     replay_code[12];/* "" or a number that replays the last clue heard here */
} hunt_cfg_t;

typedef struct {
    uint16_t id;
    char     code[12];
    char     ring[12];
} hunt_clue_t;

void hunt_init(void);

void      hunt_get_cfg(hunt_cfg_t *out);
esp_err_t hunt_set_cfg(const hunt_cfg_t *cfg, char *msg, size_t msg_len);

int  hunt_count(void);
bool hunt_clue(int i, hunt_clue_t *out);
bool hunt_clue_text(int i, char *out, size_t len);
void hunt_clip_name(uint16_t id, char *out, size_t len);

/* i = -1 adds a clue at the end. msg says what's wrong. */
esp_err_t hunt_set_clue(int i, const char *code, const char *ring, const char *text,
                        char *msg, size_t msg_len);
esp_err_t hunt_delete_clue(int i);
esp_err_t hunt_move_clue(int i, int dir);   /* -1 up, +1 down */

void      hunt_wrong_text(char *out, size_t len);
esp_err_t hunt_set_wrong_text(const char *text);
void      hunt_repeat_text(char *out, size_t len);
esp_err_t hunt_set_repeat_text(const char *text);
bool      hunt_repeat_offered(void);
#define   HUNT_REPEAT_KEY '2'

/* The furthest clue heard (-1: not started), and when (time(NULL), 0 = not known). */
int     hunt_progress(void);
int64_t hunt_progress_time(void);
void    hunt_reset(void);

/* What dialling clue `idx`'s code does (-1: the replay code, the last clue heard here). */
typedef struct {
    char clip[32];      /* what to play ("" = nothing: use the wrong-number path) */
    char ring[12];      /* "" or the phone to ring with clue ring_clue */
    int  ring_clue;
} hunt_play_t;
void hunt_dialed(int idx, hunt_play_t *out);

/* A wrong number while the hunt is on: its "try again" clip, if one is set up. */
bool hunt_wrong_clip(char *out, size_t len);

/* Rings `number` (own line or another board) with clue `clue`'s audio. */
void hunt_ring(const char *number, int clue);

/* How this board rings one of its own lines with a clip: set by telephony. */
typedef void (*hunt_ring_fn)(int line, const char *clip, int delay_s, bool repeat);
void hunt_set_ring_handler(hunt_ring_fn fn);

/* Another board asked this one to ring (POST /hunt_ring): fetch the clip from
 * src_ip with token, then ring the line with that number. */
esp_err_t hunt_accept_ring(const char *src_ip, const char *token, const char *number, int delay_s,
                           size_t size, bool repeat);

/* For GET /hunt_audio: the clip a token from hunt_ring() stands for. */
bool hunt_token_clip(const char *token, char *clip, size_t len);

/* Text-to-speech for every clue and the wrong-number message. */
esp_err_t hunt_speak(void);
/* How many clues (plus the wrong-number message) have no current audio. */
int hunt_missing_audio(void);

#ifdef __cplusplus
}
#endif
