/*
 * jitbuf.h — playout (jitter) buffer and packet loss concealment for 8 kHz
 * G.711 µ-law, plain C (host-tested).
 *
 * Packets go in by RTP timestamp as they arrive (jb_put()); audio comes out
 * one 20 ms frame at a time on a steady clock (jb_get()), a playout delay
 * behind. So a packet that arrives late or out of order is still played in
 * its place, as long as it beats its turn.
 *
 * The delay looks after itself:
 *  - Nothing to play yet (packets late, not lost): the frame is made up and
 *    the playout point waits, so the delay grows by a frame.
 *  - More buffered than the target for a while: a frame is dropped, a quiet
 *    one if there is one, and blended over, so the delay shrinks again.
 *  - Target: 40 ms, plus 4 x the RFC 3550 jitter estimate, up to 150 ms.
 *
 * A lost frame is made up from the last audio, after G.711 Appendix I:
 * the last pitch period, repeated, at full level for 10 ms and then fading
 * to silence over 50 ms. Real audio that follows is blended in over 4 ms.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define JB_FRAME  160    /* samples jb_get() returns: 20 ms at 8 kHz */
#define JB_CAP    2048   /* samples held: 256 ms (a power of two) */
#define JB_HIST   240    /* audio kept for concealment: 30 ms */
#define JB_XF     32     /* blend: 4 ms */
#define JB_GAP_MAX 1600  /* 200 ms: a longer gap is a pause, not loss */

typedef enum {
    JB_SILENT = 0,       /* nothing to play: not started, or a fade has run out */
    JB_AUDIO,            /* the frame as received */
    JB_CONCEALED,        /* all or part of it made up */
} jb_out_t;

typedef struct {
    uint32_t played;       /* frames played as received */
    uint32_t concealed;    /* frames wholly or partly made up (or faded out) */
    uint32_t filled;       /* samples made up in gaps the stream came back from
                            * within JB_GAP_MAX: lost or late audio, not the
                            * far end pausing (end of a prompt, silence) */
    uint32_t too_late;     /* packets that came after their turn, dropped */
    uint32_t dropped;      /* frames dropped to shorten the delay */
    uint32_t stretched;    /* frames waited out with nothing to play */
    uint32_t resyncs;      /* timestamp jumps: started over */
    uint16_t delay_ms;     /* playout delay now */
    uint16_t max_delay_ms;
} jb_stats_t;

typedef struct {
    uint8_t  ulaw[JB_CAP];
    uint8_t  have[JB_CAP / 8];
    bool     anchored;     /* play_ts means something */
    uint32_t play_ts;      /* the next sample to play */
    uint32_t end_ts;       /* one past the latest sample received */
    uint16_t target;       /* delay to keep, samples */
    /* shrinking: the smallest depth over a short window */
    int32_t  win_min;
    uint8_t  win_n;
    bool     shrink_due;
    uint8_t  shrink_wait;
    /* concealment */
    int16_t  hist[JB_HIST];   /* last audio played, oldest first */
    bool     hist_live;       /* there is audio to continue */
    uint16_t pitch;           /* samples; 0 = not concealing */
    uint16_t pos;
    uint32_t lost_t;          /* samples made up in a row */
    uint32_t gap;             /* samples since the last real one (saturates) */
    uint32_t gap_made;        /* of them, audibly made up */
    jb_stats_t st;
} jb_t;

/* Empty, nothing played yet. */
void jb_init(jb_t *jb);
/* A new stream (SSRC change, sequence jump): forget its timing, keep the
 * last audio so the new stream blends in. */
void jb_restart(jb_t *jb);
/* The RFC 3550 jitter estimate, in samples: sets the target delay. */
void jb_set_jitter(jb_t *jb, uint32_t jitter_samples);
/* A packet's µ-law payload at RTP timestamp ts. */
void jb_put(jb_t *jb, uint32_t ts, const uint8_t *ulaw, size_t n);
/* The next 20 ms. Call every 20 ms. out is zeros for JB_SILENT. */
jb_out_t jb_get(jb_t *jb, int16_t out[JB_FRAME]);

#ifdef __cplusplus
}
#endif
