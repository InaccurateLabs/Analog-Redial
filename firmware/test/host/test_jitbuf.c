/* Host tests for jitbuf.c: playout order, loss concealment, delay. */
#include "jitbuf.h"
#include "g711.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* A 200 Hz tone (period 40 samples), µ-law, packet k = samples k*160.. */
/* Its level creeps up so every frame is different. */
static int16_t tone(uint32_t i)
{
    return (int16_t)((6000 + (i % 16000) / 8) * sin(2 * M_PI * 200.0 * i / 8000.0));
}
static void packet(uint32_t k, uint8_t *p)
{
    for (int i = 0; i < JB_FRAME; i++) p[i] = ulaw_encode(tone(k * JB_FRAME + (uint32_t)i));
}

#define TS0 0xFFFFF000u   /* wraps during the run */

/* Runs `ticks` 20 ms ticks. arrive[k] = tick packet k arrives (-1: lost).
 * Records what each tick played into kinds[] and the frames into pcm. */
static void run(jb_t *jb, const int *arrive, int npk, int ticks, jb_out_t *kinds, int16_t *pcm)
{
    uint8_t p[JB_FRAME];
    for (int t = 0; t < ticks; t++) {
        for (int k = 0; k < npk; k++)
            if (arrive[k] == t) {
                packet((uint32_t)k, p);
                jb_put(jb, TS0 + (uint32_t)k * JB_FRAME, p, JB_FRAME);
            }
        kinds[t] = jb_get(jb, pcm + t * JB_FRAME);
    }
}

/* Whether tick t played packet k exactly. */
static int frame_is(const int16_t *pcm, int t, uint32_t k)
{
    for (int i = 0; i < JB_FRAME; i++)
        if (pcm[t * JB_FRAME + i] != ulaw_decode(ulaw_encode(tone(k * JB_FRAME + (uint32_t)i)))) return 0;
    return 1;
}

/* Index of the first frame matching packet k exactly, or -1. */
static int find_frame(const int16_t *pcm, int ticks, uint32_t k)
{
    for (int t = 0; t < ticks; t++) {
        int ok = 1;
        for (int i = 0; i < JB_FRAME && ok; i++)
            ok = pcm[t * JB_FRAME + i] == ulaw_decode(ulaw_encode(tone(k * JB_FRAME + (uint32_t)i)));
        if (ok) return t;
    }
    return -1;
}

#define NP 40
#define NT 60

static void test_steady(void)
{
    static jb_t jb;
    jb_init(&jb);
    int arrive[NP];
    for (int k = 0; k < NP; k++) arrive[k] = k;
    jb_out_t kinds[NT];
    static int16_t pcm[NT * JB_FRAME];
    run(&jb, arrive, NP, NT, kinds, pcm);
    CHECK(kinds[0] == JB_SILENT && kinds[1] == JB_SILENT && kinds[2] == JB_SILENT, "60 ms before audio");
    int t0 = find_frame(pcm, NT, 0);
    CHECK(t0 == 3, "first packet at tick %d", t0);
    for (int k = 1; k < NP; k++) CHECK(frame_is(pcm, t0 + k, (uint32_t)k), "packet %d in order", k);
    /* After the last packet, 60 ms fade out. */
    CHECK(jb.st.played == NP && jb.st.concealed == 3 && jb.st.dropped == 0, "played %u concealed %u dropped %u",
          (unsigned)jb.st.played, (unsigned)jb.st.concealed, (unsigned)jb.st.dropped);
    CHECK(jb.st.delay_ms <= 80, "delay %u", jb.st.delay_ms);
}

static void test_reorder(void)
{
    static jb_t jb;
    jb_init(&jb);
    int arrive[NP];
    for (int k = 0; k < NP; k++) arrive[k] = k;
    arrive[10] = 11; arrive[11] = 10;          /* swapped */
    arrive[20] = 21;                            /* a frame late, still in time */
    jb_out_t kinds[NT];
    static int16_t pcm[NT * JB_FRAME];
    run(&jb, arrive, NP, NT, kinds, pcm);
    int t0 = find_frame(pcm, NT, 0);
    for (int k = 0; k < NP; k++) CHECK(frame_is(pcm, t0 + k, (uint32_t)k), "packet %d in its place", k);
    CHECK(jb.st.concealed == 3 && jb.st.too_late == 0, "nothing made up: %u", (unsigned)jb.st.concealed);
}

static void test_loss(void)
{
    static jb_t jb;
    jb_init(&jb);
    int arrive[NP];
    for (int k = 0; k < NP; k++) arrive[k] = k;
    arrive[15] = -1;
    jb_out_t kinds[NT];
    static int16_t pcm[NT * JB_FRAME];
    run(&jb, arrive, NP, NT, kinds, pcm);
    int t14 = find_frame(pcm, NT, 14);
    CHECK(t14 > 0 && kinds[t14 + 1] == JB_CONCEALED, "lost frame made up");
    /* The made-up frame continues the tone: the pitch period repeated. */
    double err = 0, pw = 0;
    for (int i = 0; i < 80; i++) {
        double want = tone(15 * JB_FRAME + (uint32_t)i), got = pcm[(t14 + 1) * JB_FRAME + i];
        err += (want - got) * (want - got);
        pw += want * want;
    }
    CHECK(err < pw * 0.05, "continues the tone: error %.3f of power", err / pw);
    CHECK(kinds[t14 + 2] == JB_AUDIO, "next packet plays");
    CHECK(find_frame(pcm, NT, 16) < 0, "blended in, not played raw");
    double e16 = 0;
    for (int i = JB_XF; i < JB_FRAME; i++) {
        double d = ulaw_decode(ulaw_encode(tone(16 * JB_FRAME + (uint32_t)i))) - pcm[(t14 + 2) * JB_FRAME + i];
        e16 += d * d;
    }
    CHECK(e16 == 0, "past the blend it is the packet");
    CHECK(jb.st.concealed == 1 + 3 && jb.st.played == NP - 1, "counts: %u %u", (unsigned)jb.st.concealed,
          (unsigned)jb.st.played);
}

static void test_fade(void)
{
    static jb_t jb;
    jb_init(&jb);
    int arrive[NP];
    for (int k = 0; k < NP; k++) arrive[k] = k < 10 ? k : -1;   /* the far end goes quiet */
    jb_out_t kinds[NT];
    static int16_t pcm[NT * JB_FRAME];
    run(&jb, arrive, NP, NT, kinds, pcm);
    int t9 = find_frame(pcm, NT, 9);
    CHECK(t9 > 0, "played to packet 9");
    CHECK(kinds[t9 + 1] == JB_CONCEALED && kinds[t9 + 2] == JB_CONCEALED && kinds[t9 + 3] == JB_CONCEALED,
          "60 ms made up");
    CHECK(kinds[t9 + 4] == JB_SILENT && kinds[NT - 1] == JB_SILENT, "then silence");
    int peak = 0;
    for (int i = 0; i < JB_FRAME; i++) {
        int v = abs(pcm[(t9 + 3) * JB_FRAME + i]);
        if (v > peak) peak = v;
    }
    CHECK(peak < 4000, "fading: %d", peak);
}

static void test_stall_and_shrink(void)
{
    static jb_t jb;
    jb_init(&jb);
    int arrive[NP];
    for (int k = 0; k < NP; k++) arrive[k] = k;
    for (int k = 10; k < 16; k++) arrive[k] = 16;   /* Wi-Fi stall, then a burst */
    jb_out_t kinds[NT];
    static int16_t pcm[NT * JB_FRAME];
    run(&jb, arrive, NP, NT, kinds, pcm);
    CHECK(jb.st.stretched > 0, "waited for the late packets");
    for (int k = 10; k < 16; k++) CHECK(find_frame(pcm, NT, (uint32_t)k) >= 0 || jb.st.dropped, "packet %d", k);
    CHECK(jb.st.too_late == 0, "none thrown away late");
    CHECK(jb.st.max_delay_ms >= 100, "delay grew: %u", jb.st.max_delay_ms);
    CHECK(jb.st.dropped > 0 && jb.st.delay_ms <= 100, "then shrank: dropped %u, delay %u",
          (unsigned)jb.st.dropped, jb.st.delay_ms);
}

static void test_late_and_resync(void)
{
    static jb_t jb;
    jb_init(&jb);
    uint8_t p[JB_FRAME];
    int16_t f[JB_FRAME];
    for (uint32_t k = 0; k < 10; k++) {
        packet(k, p);
        jb_put(&jb, TS0 + k * JB_FRAME, p, JB_FRAME);
        jb_get(&jb, f);
    }
    packet(0, p);
    jb_put(&jb, TS0, p, JB_FRAME);
    CHECK(jb.st.too_late == 1, "an old packet is too late");
    jb_put(&jb, TS0 + 100000, p, JB_FRAME);
    CHECK(jb.st.resyncs == 1, "a jump starts over");
    jb_get(&jb, f);
    jb_get(&jb, f);
    jb_get(&jb, f);
    CHECK(jb_get(&jb, f) == JB_AUDIO, "plays after the jump");

    jb_restart(&jb);
    CHECK(jb_get(&jb, f) == JB_CONCEALED, "a new stream: bridge the gap from the last audio");
}

static void test_target(void)
{
    static jb_t jb;
    jb_init(&jb);
    jb_set_jitter(&jb, 0);
    CHECK(jb.target == 320, "40 ms floor");
    jb_set_jitter(&jb, 80);
    CHECK(jb.target == 640, "10 ms jitter: 80 ms");
    jb_set_jitter(&jb, 100000);
    CHECK(jb.target == 1200, "150 ms ceiling");
}

/* What counts as made up: a lost packet mid-stream, a short hole between
 * packets (Asterisk's 144-sample last frame of a file); not the fade after
 * the stream stops, nor the start of the next talkspurt. */
static void test_filled_count(void)
{
    static jb_t jb; jb_init(&jb);
    static int16_t pcm[200 * JB_FRAME];
    uint8_t p[JB_FRAME];
    uint32_t ts = TS0;
    int t = 0;
    /* 20 packets, the 10th lost, the 15th 144 samples long (16-sample hole). */
    for (int k = 0; k < 20; k++, t++) {
        packet((uint32_t)k, p);
        if (k != 9) jb_put(&jb, ts, p, k == 14 ? 144 : JB_FRAME);
        ts += JB_FRAME;
        jb_get(&jb, pcm + t * JB_FRAME);
    }
    for (int i = 0; i < 8; i++, t++) jb_get(&jb, pcm + t * JB_FRAME);   /* drain */
    CHECK(jb.st.filled == JB_FRAME + 16, "mid-stream: filled %u, want %u", (unsigned)jb.st.filled, JB_FRAME + 16);
    /* Pause of 1.5 s (same clock), then the stream comes back. */
    for (int i = 0; i < 75; i++, t++) jb_get(&jb, pcm);
    ts += 75 * JB_FRAME + 8 * JB_FRAME;
    for (int k = 0; k < 10; k++) {
        packet((uint32_t)k, p);
        jb_put(&jb, ts, p, JB_FRAME);
        ts += JB_FRAME;
        jb_get(&jb, pcm);
    }
    CHECK(jb.st.filled == JB_FRAME + 16, "after a pause: filled %u, want %u", (unsigned)jb.st.filled, JB_FRAME + 16);
    CHECK(jb.st.concealed > 2, "the fade still shows as concealed frames: %u", (unsigned)jb.st.concealed);
}

int main(void)
{
    test_steady();
    test_reorder();
    test_loss();
    test_fade();
    test_stall_and_shrink();
    test_late_and_resync();
    test_target();
    test_filled_count();
    if (fails) { printf("test_jitbuf: %d failed\n", fails); return 1; }
    printf("test_jitbuf: ok\n");
    return 0;
}
