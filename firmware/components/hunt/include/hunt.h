/* hunt.h -- the scavenger hunt (Settings -> Scavenger hunt).
 *
 * A list of steps. Everything in a step happens on one phone ("phone": "" =
 * the board the hunt is set up on, else a board-to-board number):
 *   - how it starts: the phone rings (ring: after delay_s, up to `rings`
 *     times; not on the first step), or someone dials `code` on it;
 *   - what it says (hunt_<id>.wav);
 *   - optionally a question: the phone then listens for `answer` in the same
 *     call. Wrong: the wrong-answer message, then the question again. Right:
 *     the "when right" text (hunt_<id>c.wav), and the step is finished.
 * A step without a question is a clue: finished once it has been spoken.
 * When a step finishes for the first time, the next step can start: if it
 * rings, its phone rings after its wait; if it starts by dialling, its number
 * works from then on. Hanging up before answering leaves the step unfinished:
 * dialling its number again asks again, and a step that rang rings again.
 *
 * Progress is the furthest step finished. With in_order on, a step's number
 * only works once the step before it is finished. After timeout_h hours
 * without progress the hunt starts over. A wrong number while the hunt is on
 * can play its own "try again" message. The board's other dial codes keep
 * working.
 *
 * Repeats: with repeat_offer on, a clue ends with the repeat sentence ("To
 * hear that again, dial 2.") and the phone waits a few seconds for a 2
 * (telephony.c). replay_code, if set, plays the last step heard here again.
 *
 * Ringing another board: POST /hunt_ring (n = number, d = delay, t = one-time
 * token, s = the clip's size, r = repeat, c = rings, h = hunt id, k = step);
 * that board fetches the step's audio (GET /hunt_audio?t=token), rings, plays
 * it when answered and, with the same hunt, asks its question and carries on.
 *
 * Several phones: hunt_send() tells each phone in the hunt (POST /hunt_peer
 * op=sync, with a one-time token); each fetches the hunt (GET /hunt_export)
 * and the audio it needs, then reports back (op=synced). Such a board is a
 * follower: its hunt can only be changed where it was set up. Progress is
 * shared (op=progress), and "start over" bumps the epoch so older news is
 * ignored.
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
#define HUNT_RING_WAIT_DEFAULT 30   /* a ringing step's wait when the step leaves it blank */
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
} hunt_cfg_t;

#define HUNT_RINGS_DEFAULT 3
#define HUNT_RINGS_MAX     5

typedef struct {
    uint16_t id;
    char     phone[12];  /* "" the board the hunt is set up on, or a board-to-board number */
    bool     ring;       /* starts by ringing the phone (else by dialling code on it) */
    bool     follow;     /* starts right after the step before, in the same call (same phone; ring false, no code) */
    char     code[12];   /* dialled to start it (ring == false) */
    uint16_t delay_s;    /* ring: after the step before finished; HUNT_DELAY_DEFAULT = HUNT_RING_WAIT_DEFAULT */
    uint8_t  rings;      /* ring: how many times if nobody answers (1-5) */
    char     answer[12]; /* "" = a clue; else a question and its answer */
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
/* What a question's step says when the answer is right ("" if none). */
bool hunt_clue_right(int i, char *out, size_t len);
void hunt_clip_name(uint16_t id, char *out, size_t len);
void hunt_right_clip_name(uint16_t id, char *out, size_t len);

/* i = -1 adds a step at the end. delay_s < 0: the hunt's usual wait. answer "" = a clue.
 * msg says what's wrong. */
enum { HUNT_START_DIAL, HUNT_START_RING, HUNT_START_FOLLOW };
esp_err_t hunt_set_clue(int i, const char *phone, int start, const char *code, int delay_s, int rings,
                        const char *text, const char *answer, const char *right, char *msg, size_t msg_len);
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

/* What a hunt number or an answer does. */
typedef struct {
    char clip[32];      /* what to play ("" = nothing: a short tone) */
    bool repeat;        /* a clue: offer the repeat after it */
    bool too_early;     /* clues in order, and not reached yet: the "try again" path */
    int  question;      /* >= 0: the step whose question this is (listen for its answer); -1: none */
    int  answer_len;
    bool wrong;         /* hunt_answer(): wrong (clip = the wrong-answer message, "" if none) */
    char ring[12];      /* "" or the phone to ring with step ring_clue */
    int  ring_clue;
    int  ring_delay_s;
    int  next;          /* >= 0: the step that follows in the same call once this has played; -1: none */
} hunt_play_t;
/* A hunt number was dialled: idx = its step (-1: the replay code, the last step heard here). */
void hunt_dialed(int idx, hunt_play_t *out);
/* A rung line was answered and played step `step` (telephony). Fills out->question for a
 * question (listen for the answer); a clue carries the hunt on. */
void hunt_ring_answered(int step, hunt_play_t *out);
/* The digits dialled after step `step`'s question. */
void hunt_answer(int step, const char *digits, hunt_play_t *out);
/* The handset went down before step `step`'s question was answered (or before
 * it started, when it was to follow in the same call). */
void hunt_question_abandoned(int step);
/* The step that follows in the same call (hunt_play_t.next): what to play. */
void hunt_follow(int step, hunt_play_t *out);
/* Rings what out->ring asks for (after hunt_dialed(), hunt_answer(), ...). */
void hunt_play_ring(const hunt_play_t *out);

/* A wrong number while the hunt is on: its "try again" clip, if one is set up. */
bool hunt_wrong_clip(char *out, size_t len);

/* Rings step `clue`'s phone (own line or another board), after delay_s. */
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
/* GET /hunt_export: the hunt as text, line by line, and a step's audio (id 0: the wrong-answer message,
 * id + HUNT_RIGHT_CLIP_ID: the step's "when right" text). */
#define HUNT_RIGHT_CLIP_ID 0x10000u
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
