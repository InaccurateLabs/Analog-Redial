/* hunt.h -- the scavenger hunt (Settings -> Scavenger hunt).
 *
 * A list of steps. A step is one thing a phone says (spoken by text-to-speech,
 * stored as hunt_<id>.wav), how it reaches the players, and what they dial next:
 *   - ring (optional, not on the first step): the step comes as a call. That
 *     phone (another board's board-to-board number, or one of this board's
 *     own lines) rings delay_s after the step before finished, up to `rings`
 *     times, and whoever answers hears the step.
 *   - code + at (optional): the answer. Dialling it on the phone "at" finishes
 *     the step: the next step plays there at once, or (if the next step
 *     rings) its phone rings after its wait.
 * A step without an answer finishes as soon as it has been spoken; if the
 * next step rings, it rings then ("Good job, I'll call you soon").
 * The first step starts when start_code is dialled on start_at (usually 0,
 * taking over the operator while the hunt is on). The last step is the one
 * nothing follows.
 *
 * Phones ("at", "ring", start_at): "" = the board the hunt is set up on,
 * "*" = every phone in the hunt, "@" (at only) = the phone the step is heard
 * on, else a phone's board-to-board number.
 *
 * Progress is the furthest step reached. With in_order on, a step's answer
 * only works once that step has been reached. After timeout_h hours without a
 * new step the hunt starts over. A wrong number while the hunt is on can play
 * its own "try again" message. The board's other dial codes keep working.
 *
 * Repeats: with repeat_offer on, a step that has an answer ends with the
 * repeat sentence ("To hear that again, dial 2."), and the phone then waits a
 * few seconds for a 2 (telephony.c). replay_code, if set, plays the last step
 * heard on this board again at any time.
 *
 * Ringing another board: POST /hunt_ring (n = number, d = delay, t = one-time
 * token, s = the clip's size, r = repeat, c = rings, h = hunt id, k = step);
 * that board fetches the step's audio (GET /hunt_audio?t=token), rings, plays
 * it when answered, and (if it has the same hunt) carries on from that step.
 *
 * Several phones: hunt_send() tells each phone in the hunt (POST /hunt_peer
 * op=sync, with a one-time token); each fetches the hunt (GET /hunt_export)
 * and the audio of the steps it can set off, then reports back (op=synced).
 * Such a board is a follower: its hunt can only be changed where it was set
 * up. Progress is shared (op=progress: hunt id, epoch, progress, on/off), and
 * "start over" bumps the epoch so older news is ignored.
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
#define HUNT_DELAY_DEFAULT 0xFFFF
#define HUNT_DELAY_MAX     3600
#define HUNT_TEXT_MAX   240
#define HUNT_RX_CLIP    "hunt_rx.wav"   /* a clue fetched from another board */

typedef struct {
    bool     enabled;
    bool     in_order;
    uint16_t timeout_h;      /* 0 = never start over by itself */
    uint16_t ring_delay_s;   /* before a "ring" clue's phone rings */
    bool     repeat_offer;   /* each clue ends with the repeat sentence; 2 replays it */
    char     replay_code[12];/* "" or a number that replays the last clue heard here */
    char     start_code[12]; /* dialled to start the first step */
    char     start_at[12];   /* where: "" the hunt's own board, "*" any phone, or a number */
} hunt_cfg_t;

#define HUNT_RINGS_DEFAULT 3
#define HUNT_RINGS_MAX     5

typedef struct {
    uint16_t id;
    char     code[12];   /* the answer: "" = none, the step finishes once spoken */
    char     at[12];     /* where the answer is dialled: "" the hunt's own board, "*" any phone, "@" where the step is heard, or a number */
    char     ring[12];   /* "" or the phone that rings with this step */
    uint16_t delay_s;    /* after the step before finished; HUNT_DELAY_DEFAULT = the hunt's own setting */
    uint8_t  rings;      /* how many times it rings if nobody answers (1-5) */
} hunt_clue_t;

#define HUNT_PEERS_MAX 8
enum { HUNT_PEER_NONE, HUNT_PEER_SENDING, HUNT_PEER_OK, HUNT_PEER_FAILED };
typedef struct {
    char    name[32];
    char    number[12];
    char    ip[16];       /* "" = not found on the network */
    int     state;        /* HUNT_PEER_*: the last send */
    char    msg[72];
    int64_t when_s;       /* uptime of that */
} hunt_peer_t;

void hunt_init(void);

void      hunt_get_cfg(hunt_cfg_t *out);
esp_err_t hunt_set_cfg(const hunt_cfg_t *cfg, char *msg, size_t msg_len);

int  hunt_count(void);
bool hunt_clue(int i, hunt_clue_t *out);
bool hunt_clue_text(int i, char *out, size_t len);
void hunt_clip_name(uint16_t id, char *out, size_t len);

/* i = -1 adds a step at the end. delay_s < 0: the hunt's usual wait. msg says what's wrong. */
esp_err_t hunt_set_clue(int i, const char *code, const char *at, const char *ring, int delay_s, int rings,
                        const char *text, char *msg, size_t msg_len);
/* The number that starts the first step, and where it's dialled. */
esp_err_t hunt_set_start(const char *code, const char *at, char *msg, size_t msg_len);
/* The phone step i is heard on, and the phone its answer is dialled on ("" this hunt's board, "*" any). */
void      hunt_step_place(int i, char *out, size_t len);
void      hunt_step_answer_place(int i, char *out, size_t len);
/* Whether clue i's number is dialled on this board. */
bool      hunt_clue_here(int i);
/* Deletes every clue and forgets a hunt received from another board. */
void      hunt_clear(void);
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

/* What dialling a hunt number does: idx = the step it sets off (s_n: the end
 * of the hunt; -1: the replay code, the last step heard here). */
typedef struct {
    char clip[32];      /* what to play ("" = nothing here) */
    bool repeat;        /* offer the repeat after it */
    bool too_early;     /* clues in order, and not reached yet: the "try again" path */
    bool done;          /* the last answer: the hunt is over */
    char ring[12];      /* "" or the phone to ring with step ring_clue */
    int  ring_clue;
    int  ring_delay_s;
} hunt_play_t;
void hunt_dialed(int idx, hunt_play_t *out);
/* A rung line was answered and played step `step` (telephony): carry on from it. */
void hunt_ring_answered(int step);

/* A wrong number while the hunt is on: its "try again" clip, if one is set up. */
bool hunt_wrong_clip(char *out, size_t len);

/* Rings `number` (own line or another board) with step `clue`, after delay_s. */
void hunt_ring(const char *number, int clue, int delay_s);

/* How this board rings one of its own lines with a clip: set by telephony.
 * step >= 0: a step of this board's hunt (hunt_ring_answered() when it plays). */
typedef void (*hunt_ring_fn)(int line, const char *clip, int delay_s, bool repeat, int rings, int step);
void hunt_set_ring_handler(hunt_ring_fn fn);

/* Another board asked this one to ring (POST /hunt_ring): fetch the clip from
 * src_ip with token, then ring the line with that number. */
esp_err_t hunt_accept_ring(const char *src_ip, const char *token, const char *number, int delay_s,
                           size_t size, bool repeat, int rings, uint32_t hid, int step);

/* For GET /hunt_audio: the clip a token from hunt_ring() stands for. */
bool hunt_token_clip(const char *token, char *clip, size_t len);

/* ---- several phones ---- */
/* The other phones in the hunt, with what each said about the last send. */
int       hunt_peers(hunt_peer_t *out, int max);
/* Sends the hunt to them. msg says what happened. */
esp_err_t hunt_send(char *msg, size_t msg_len);
/* Changed since it was last sent (on the board it's set up on). */
bool      hunt_unsent(void);
/* True if this board's hunt came from another board (whose name and address these return). */
bool      hunt_follower(char *owner_name, size_t name_len, char *owner_ip, size_t ip_len);
/* POST /hunt_peer from another board. */
esp_err_t hunt_accept_sync(const char *src_ip, const char *token);   /* INVALID_STATE: has its own hunt */
esp_err_t hunt_peer_progress(const char *src_ip, uint32_t hid, uint32_t epoch, int prog, bool enabled);
void      hunt_sync_report(const char *src_ip, bool ok, const char *msg);
/* GET /hunt_export: the hunt as text, line by line, and a step's audio (id 0: the wrong-answer message). */
bool      hunt_export_line(int k, char *out, size_t len);
bool      hunt_export_clip(unsigned id, char *clip, size_t len);

/* Text-to-speech for every clue and the wrong-number message. */
esp_err_t hunt_speak(void);
int       hunt_speech_count(void);
bool      hunt_speech_item(int i, char *name, size_t name_len, char *text, size_t text_len);
/* How many clues (plus the wrong-number message) have no current audio. */
int hunt_missing_audio(void);

#ifdef __cplusplus
}
#endif
