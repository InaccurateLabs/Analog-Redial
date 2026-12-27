/*
 * aec.h — acoustic echo canceller (NLMS), fixed point, 8 kHz.
 *
 * Cancels this board's OWN earpiece -> mic leak: whatever the far end sends
 * us gets played out the handset earpiece, leaks back into the handset mic,
 * and would otherwise be sent straight back to them as an echo of their own
 * voice. The canceller predicts that leaked copy from the signal we played
 * (the "reference") and subtracts it from the mic signal before it goes out.
 *
 * WHY 8 kHz AND NOT THE ENGINE'S 48 kHz: cost is 2 MACs per tap per sample,
 * and the filter has to span the echo path in TIME -- so the same physical
 * path costs 6x as many taps at 48 kHz. Measured tail here is ~9 ms, which
 * is ~430 taps at 48 kHz (~41M MAC/s, roughly half of a 160 MHz core with no
 * FPU) versus ~72 taps at 8 kHz. The uplink is decimated to 8 kHz for G.711
 * anyway, so cancelling at 8 kHz costs nothing in quality.
 *
 * WHY A BULK DELAY IS COMPENSATED SEPARATELY: `echoprobe` (bringup.c) on real
 * hardware measured the leak arriving ~36-41 ms after playout, with only ~9 ms
 * of actual ringing after that -- but that measurement used a standalone burst
 * outside a call. Aligning the reference by an offset first means the
 * adaptive part doesn't have to spend taps re-learning a delay that's mostly
 * just fixed I2S DMA buffering.
 *
 * THE FILTER IS WIDER THAN THAT TAIL SUGGESTS, on purpose: `aec sweep`
 * (bringup.c) run live against a real call found TWO separate ERLE peaks,
 * roughly 20 ms and 36 ms, both real and reproducible run to run -- not
 * measurement noise, but (most likely) two distinct leak paths landing at
 * different delays (plausibly an electrical leak arriving sooner, and the
 * acoustic earpiece->mic leak echoprobe characterized arriving later, though
 * that's inferred from the timing pattern rather than confirmed directly).
 * A filter narrower than the gap between them can only capture one at a
 * time -- whichever the anchor happens to favor -- which is exactly what
 * capped ERLE around 10-16 dB instead of cancelling both together. AEC_TAPS
 * and AEC_DEFAULT_DELAY_MS are sized so one anchor brackets both.
 *
 * AEC_DEFAULT_DELAY_MS and any measured delay are where the window STARTS, so
 * they must sit a little before the echo begins: the web UI's Measure step
 * reports where the echo peaks and suggests a start 15 ms earlier.
 *
 * NOT modelled: nonlinearity (speaker/SLIC distortion, a carbon microphone)
 * and any path change faster than the filter adapts. A moving handset
 * re-converges in well under a second. What's left over while only the far
 * end talks is turned down about 10 dB (residual echo suppression), and is
 * let straight through again as soon as anyone on this end talks.
 *
 * Host test: firmware/test/host/test_aec.c (run.sh).
 */
#pragma once

#include "esp_err.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AEC_RATE_HZ   8000
/* 320 taps = 40 ms at 8 kHz. Anchored at AEC_DEFAULT_DELAY_MS=6 (what Measure
 * suggests on SMD4 boards with both a rotary and a touch-tone set: echo peak
 * ~21 ms), the window spans 6-46 ms -- bracketing both observed ERLE peaks
 * (~20 ms and ~36 ms, see above) with margin for a different board or handset. Cost: 320 taps * 8000 Hz * 2 MACs
 * = 5.1M MAC/s, ~32% of a 160 MHz core with no FPU -- more than the original
 * 192-tap estimate (~19%) but still far under the ~half-a-core cost 48 kHz
 * cancellation would have been for the same time span. */
#define AEC_TAPS      320
#define AEC_DEFAULT_DELAY_MS 6
#define AEC_MAX_DELAY_MS     60

typedef struct {
    bool     enabled;
    uint32_t delay_ms;
    /* Echo return loss enhancement: how much quieter the outgoing signal got.
     * 0 means "no measurable improvement" -- either not converged yet, or
     * there is no linear echo on this line to remove. Meaningful only while
     * the far end is actually talking (there's nothing to cancel in silence). */
    int      erle_db;
    /* Percent of recent blocks where adaptation was frozen because near-end
     * speech was detected. Sustained ~100% while only the far end is talking
     * means the double-talk detector is mis-firing and the filter can never
     * learn; sustained 0% during genuine double-talk risks divergence. */
    int      freeze_pct;
    bool     converged; /* has produced real cancellation at least once */
    /* Time aec_process() took per call (one 10 ms block), average and worst,
     * since the last read. It runs on its own task (audio.c's aec_task), so
     * a slow block delays the uplink, not playback; audio_timing()'s
     * aec_drops counts blocks it fell too far behind on. */
    uint32_t avg_us;
    uint32_t max_us;
} aec_status_t;

/* Saved with the web page's Enable switch (board_aec_on_set). At boot a line
 * is switched back on only if its saved value equals this, so a setting saved
 * by an older canceller is ignored. Bump it when a canceller change means the
 * saved delay should be measured again before the switch is trusted.
 * 1 = the v1.2 canceller, whose Measure suggests the echo's onset. */
#define AEC_SAVE_VERSION 1

/* Also restores each line's saved Enable switch (see AEC_SAVE_VERSION). */
esp_err_t aec_init(void);

/* Runtime toggle. Disabling resets the filter, so re-enabling starts clean
 * rather than resuming from weights adapted to a since-ended call. */
void aec_set_enabled(int line, bool on);
bool aec_is_enabled(int line);

/* Gives back the canceller's big per-line buffers (about 6.6 KB each) for a while, for a job that
 * needs the memory (a TLS download on a 2-line board). Only lines whose canceller isn't running a
 * call; it is switched off first and the audio task given time to leave it. Returns true if
 * anything was released. aec_restore_buffers() turns those lines' AEC back on (fresh weights,
 * which is how every enable starts anyway). If memory is short again by then, a line stays off
 * until its next enable or a reboot, and the log says so. */
bool aec_release_buffers(void);
void aec_restore_buffers(void);

/* Memory-heavy jobs (a TLS download: speech, weather, provisioner): they dip free memory far
 * below normal by design. mem_job_begin()/mem_job_end() bracket one (nestable, any task), so
 * the low-memory warning can leave those dips out: mem_low_point() is the lowest free memory
 * since boot outside them, as far as it can tell (a dip outside a job that stays above an
 * earlier job's dip can't be seen; the since-boot minimum is all the heap keeps). */
void     mem_job_begin(void);
void     mem_job_end(void);
bool     mem_job_active(void);
uint32_t mem_low_point(void);

/* A web page being sent and a TLS connection each take 35-45 KB for a moment; a two-line board has about 65 KB free, so
 * both at once left 1.5-6 KB (electrical, 2026-12-26). While memory is short they take turns: a connection waits up to
 * 3 s for the page being sent, and a page waits before it starts while a connection is up (webui.c). Bracket every
 * connection, one by one, not the whole job: a speech job makes a dozen with pauses between. */
void mem_tls_begin(void);
void mem_tls_end(void);
bool mem_tls_in_the_way(void);     /* for the page: a connection is up and memory is short */
void mem_page_busy(bool busy);     /* the calling task starts / has finished sending a page */

/* One secure (TLS) job at a time: two handshakes at once need about 90 KB, and the first to finish
 * would start the web server again (webui_resume) in the middle of the other's. Take it before
 * pausing the web server or measuring memory. Nestable within a task; end it in the same task.
 * False = another job still had it after wait_ms. From the web server's own task keep wait_ms short
 * (NET_JOB_WAIT_HTTPD_MS): the job holding it may be waiting for that task, to pause the server. */
#define NET_JOB_WAIT_HTTPD_MS 8000
bool net_job_begin(uint32_t wait_ms);
void net_job_end(void);
/* Keep new jobs from starting for the next `ms`: an upload from a web page calls this with every
 * piece, since a job that pauses the web server cuts the upload off (2026-12-25). A job already
 * running isn't affected. net_job_begin() waits for it, up to its wait_ms. */
void net_job_hold(uint32_t ms);

/* audio.c says when the canceller is actually running (a call is reading its
 * output). The CPU is held at full speed only then, so a line left enabled
 * doesn't keep an idle board out of its low-power mode. */
void aec_set_in_use(int line, bool in_use);

esp_err_t aec_set_delay_ms(int line, uint32_t ms);

/* Drop adapted state (call teardown, delay change, handset moved). */
void aec_reset(int line);

/*
 * One block, all at AEC_RATE_HZ. `ref` is what was played toward the earpiece,
 * `near` is what the mic captured, `out` receives near minus the predicted
 * echo. `out` may alias `near`. Passthrough (out == near) when disabled.
 *
 * `ref` and `near` MUST be sampled at the same point in the pipeline -- the
 * fixed offset between them is exactly what AEC_DELAY_MS compensates. Taking
 * the reference from where RTP packets arrive instead would add the (variable)
 * playout buffer depth on top, which no fixed delay can correct for.
 */
void aec_process(int line, const int16_t *ref, const int16_t *near,
                 int16_t *out, size_t n);

void aec_get_status(int line, aec_status_t *st);

#ifdef __cplusplus
}
#endif
