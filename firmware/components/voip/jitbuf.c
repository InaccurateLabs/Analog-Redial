/*
 * jitbuf.c — playout buffer and loss concealment. See jitbuf.h.
 */
#include "jitbuf.h"
#include "g711.h"
#include <string.h>

#define MIN_TARGET    320     /* 40 ms */
#define MAX_TARGET    1200    /* 150 ms */
#define START_TARGET  480     /* 60 ms, until there is a jitter estimate */
#define WIN           10      /* frames: shrink is judged every 200 ms */
#define SHRINK_SLACK  80      /* depth this far over the target, all window: shrink */
#define FORCE_EXCESS  480     /* this far over: drop a frame even if it isn't quiet */
#define SHRINK_PATIENCE 10    /* frames to wait for a quiet one */
#define QUIET         256     /* mean |sample| below this (about -42 dBFS) is quiet */
#define FADE_START    80      /* made-up audio: full level for 10 ms */
#define FADE_LEN      400     /* then to silence over 50 ms */
#define PMIN          40      /* pitch search: 5 to 15 ms */
#define PMAX          120
#define CORR_WIN      80

#define IDX(ts) ((ts) & (JB_CAP - 1))

static inline bool has(const jb_t *jb, uint32_t ts)
{
    uint32_t i = IDX(ts);
    return jb->have[i >> 3] & (1u << (i & 7));
}

static void clear_frame(jb_t *jb, uint32_t ts)
{
    for (uint32_t k = 0; k < JB_FRAME; k++) {
        uint32_t i = IDX(ts + k);
        jb->have[i >> 3] &= (uint8_t)~(1u << (i & 7));
    }
}

static int count_frame(const jb_t *jb, uint32_t ts)
{
    int v = 0;
    for (uint32_t k = 0; k < JB_FRAME; k++) v += has(jb, ts + k);
    return v;
}

void jb_init(jb_t *jb)
{
    memset(jb, 0, sizeof(*jb));
    jb->target = START_TARGET;
    jb->win_min = INT32_MAX;
    jb->gap = JB_GAP_MAX + 1;
}

void jb_restart(jb_t *jb)
{
    jb->anchored = false;
    memset(jb->have, 0, sizeof(jb->have));
    jb->win_min = INT32_MAX;
    jb->win_n = 0;
    jb->shrink_due = false;
}

void jb_set_jitter(jb_t *jb, uint32_t j)
{
    uint32_t t = j >= MAX_TARGET ? MAX_TARGET : MIN_TARGET + 4 * j;
    jb->target = (uint16_t)(t > MAX_TARGET ? MAX_TARGET : t);
}

static void anchor(jb_t *jb, uint32_t ts)
{
    memset(jb->have, 0, sizeof(jb->have));
    jb->anchored = true;
    jb->play_ts = ts - jb->target;
    jb->end_ts = ts;
    jb->gap = JB_GAP_MAX + 1;   /* what came before isn't a gap in this stream */
    jb->win_min = INT32_MAX;
    jb->win_n = 0;
    jb->shrink_due = false;
}

void jb_put(jb_t *jb, uint32_t ts, const uint8_t *ulaw, size_t n)
{
    if (!n || n > JB_CAP / 2) return;
    if (!jb->anchored) anchor(jb, ts);
    int32_t d = (int32_t)(ts - jb->play_ts);
    if (d + (int32_t)n > JB_CAP || d < -(int32_t)(4 * JB_CAP)) {
        /* Far ahead (a stall, or the far end's clock jumped) or far behind:
         * start over from this packet. */
        anchor(jb, ts);
        jb->st.resyncs++;
    } else if (d + (int32_t)n <= 0) {
        jb->st.too_late++;
        return;
    }
    for (size_t k = 0; k < n; k++) {
        uint32_t t = ts + (uint32_t)k;
        if ((int32_t)(t - jb->play_ts) < 0) continue;   /* this part's turn has gone */
        uint32_t i = IDX(t);
        jb->ulaw[i] = ulaw[k];
        jb->have[i >> 3] |= (uint8_t)(1u << (i & 7));
    }
    if ((int32_t)(ts + (uint32_t)n - jb->end_ts) > 0) jb->end_ts = ts + (uint32_t)n;
}

/* ---- concealment ---- */

/* The pitch period of the last audio: the lag whose copy best matches the
 * last 10 ms (normalised cross-correlation, integer). */
static uint16_t find_pitch(const int16_t *h)
{
    const int16_t *x = h + JB_HIST - CORR_WIN;
    float best_score = -1.0f;
    uint16_t best = PMIN;
    for (int p = PMIN; p <= PMAX; p++) {
        const int16_t *y = x - p;
        int32_t c = 0, e = 1;          /* samples / 16: 80 x 2048^2 fits */
        for (int k = 0; k < CORR_WIN; k++) {
            int32_t a = x[k] >> 4, b = y[k] >> 4;
            c += a * b;
            e += b * b;
        }
        if (c <= 0) continue;
        float score = (float)c * (float)c / (float)e;   /* once per loss: soft float is fine */
        if (score > best_score) {
            best_score = score;
            best = (uint16_t)p;
        }
    }
    return best;
}

static void conceal_begin(jb_t *jb)
{
    jb->pitch = find_pitch(jb->hist);
    jb->pos = 0;
    jb->lost_t = 0;
}

/* The next made-up sample: the last pitch period over again, fading. */
static int16_t synth(jb_t *jb)
{
    if (!jb->hist_live) return 0;
    if (!jb->pitch) conceal_begin(jb);
    int32_t v = jb->hist[JB_HIST - jb->pitch + jb->pos];
    if (++jb->pos >= jb->pitch) jb->pos = 0;
    uint32_t t = jb->lost_t++;
    if (t >= FADE_START + FADE_LEN) return 0;
    jb->gap_made++;
    if (t > FADE_START) v = v * (int32_t)(FADE_LEN - (t - FADE_START)) / FADE_LEN;
    return (int16_t)v;
}

static bool faded_out(const jb_t *jb)
{
    return !jb->hist_live || (jb->pitch && jb->lost_t >= FADE_START + FADE_LEN);
}

static void hist_push(jb_t *jb, const int16_t *f)
{
    memmove(jb->hist, jb->hist + JB_FRAME, (JB_HIST - JB_FRAME) * sizeof(int16_t));
    memcpy(jb->hist + JB_HIST - JB_FRAME, f, JB_FRAME * sizeof(int16_t));
    jb->hist_live = true;
}

static bool quiet(const jb_t *jb, uint32_t ts)
{
    int32_t sum = 0;
    for (uint32_t k = 0; k < JB_FRAME; k++) {
        int16_t s = ulaw_decode(jb->ulaw[IDX(ts + k)]);
        sum += s < 0 ? -s : s;
    }
    return sum / JB_FRAME < QUIET;
}

/* Samples with nothing received: a gap so far. */
static void gap_grow(jb_t *jb, uint32_t n)
{
    jb->gap = jb->gap > JB_GAP_MAX ? jb->gap : jb->gap + n;
}

/* A real sample after a gap: if it was short, it was loss, and what was made
 * up for it counts. */
static void gap_end(jb_t *jb)
{
    if (jb->gap && jb->gap <= JB_GAP_MAX) jb->st.filled += jb->gap_made;
    jb->gap = 0;
    jb->gap_made = 0;
}

/* Track the depth over the window; ask for a shrink when it stayed high. */
static void judge_depth(jb_t *jb, int32_t depth)
{
    if (depth < jb->win_min) jb->win_min = depth;
    if (++jb->win_n < WIN) return;
    if (jb->win_min > (int32_t)jb->target + SHRINK_SLACK && !jb->shrink_due) {
        jb->shrink_due = true;
        jb->shrink_wait = 0;
    }
    jb->win_min = INT32_MAX;
    jb->win_n = 0;
}

jb_out_t jb_get(jb_t *jb, int16_t out[JB_FRAME])
{
    memset(out, 0, JB_FRAME * sizeof(int16_t));
    if (!jb->anchored) {
        gap_grow(jb, JB_FRAME);
        if (faded_out(jb)) return JB_SILENT;
        for (int k = 0; k < JB_FRAME; k++) out[k] = synth(jb);
        jb->st.concealed++;
        return JB_CONCEALED;
    }

    int32_t depth = (int32_t)(jb->end_ts - jb->play_ts);
    /* A gap with plenty behind it (silence the far end didn't send, or the
     * end of a stall): skip it rather than play it out. */
    while (depth > (int32_t)jb->target + 2 * JB_FRAME && count_frame(jb, jb->play_ts) == 0) {
        jb->play_ts += JB_FRAME;
        depth -= JB_FRAME;
        jb->st.dropped++;
    }
    jb->st.delay_ms = (uint16_t)(depth > 0 ? depth / 8 : 0);
    if (jb->st.delay_ms > jb->st.max_delay_ms) jb->st.max_delay_ms = jb->st.delay_ms;
    judge_depth(jb, depth);

    int v = count_frame(jb, jb->play_ts);

    /* Shrink: drop this frame (quiet, or we've waited long enough, or far
     * too much is buffered) and blend from it into the next. */
    int16_t from[JB_XF];
    bool blend_from_dropped = false;
    if (jb->shrink_due && v == JB_FRAME && depth > (int32_t)jb->target + JB_FRAME &&
        (quiet(jb, jb->play_ts) || ++jb->shrink_wait > SHRINK_PATIENCE ||
         depth > (int32_t)jb->target + FORCE_EXCESS)) {
        for (int k = 0; k < JB_XF; k++) from[k] = ulaw_decode(jb->ulaw[IDX(jb->play_ts + (uint32_t)k)]);
        clear_frame(jb, jb->play_ts);
        jb->play_ts += JB_FRAME;
        depth -= JB_FRAME;
        jb->st.dropped++;
        jb->shrink_due = false;
        jb->win_min = INT32_MAX;
        jb->win_n = 0;
        blend_from_dropped = true;
        v = count_frame(jb, jb->play_ts);
    }

    if (v == 0) {
        /* Nothing for this frame. Audio after it: lost, move on. Nothing
         * after it: late, wait for it (the delay grows by a frame). */
        bool stall = depth <= JB_FRAME;
        if (stall) jb->st.stretched++;
        else jb->play_ts += JB_FRAME;
        gap_grow(jb, JB_FRAME);
        if (faded_out(jb)) return JB_SILENT;
        for (int k = 0; k < JB_FRAME; k++) out[k] = synth(jb);
        if (blend_from_dropped)
            for (int k = 0; k < JB_XF; k++) out[k] = (int16_t)((from[k] * (JB_XF - k) + out[k] * k) / JB_XF);
        jb->st.concealed++;
        return JB_CONCEALED;
    }

    /* Audio: what came, with any missing samples made up. */
    bool concealing = jb->pitch != 0;
    for (uint32_t k = 0; k < JB_FRAME; k++) {
        uint32_t t = jb->play_ts + k;
        if (has(jb, t)) {
            if (jb->gap) gap_end(jb);
            out[k] = ulaw_decode(jb->ulaw[IDX(t)]);
        } else {
            gap_grow(jb, 1);
            out[k] = synth(jb);
        }
    }
    /* Blend in from where the made-up audio (or the dropped frame) was going. */
    if (blend_from_dropped) {
        for (int k = 0; k < JB_XF; k++) out[k] = (int16_t)((from[k] * (JB_XF - k) + out[k] * k) / JB_XF);
    } else if (concealing && v == JB_FRAME) {
        for (int k = 0; k < JB_XF; k++) {
            int32_t c = synth(jb);
            out[k] = (int16_t)((c * (JB_XF - k) + out[k] * k) / JB_XF);
        }
        jb->gap_made = 0;   /* the blend's own made-up samples aren't a gap */
    }
    clear_frame(jb, jb->play_ts);
    jb->play_ts += JB_FRAME;
    jb->pitch = 0;
    jb->lost_t = 0;
    hist_push(jb, out);
    if (v == JB_FRAME) { jb->st.played++; return JB_AUDIO; }
    jb->st.concealed++;
    return JB_CONCEALED;
}
