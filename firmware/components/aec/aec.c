#include "aec.h"
#include "board.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "esp_timer.h"
#include "esp_system.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "aec";

#define NLINES 2

/* Reference history ring. Must hold the bulk delay plus the tap span; sized
 * to a power of two so indexing is a mask instead of a modulo (this is the
 * hot loop -- AEC_TAPS multiply-accumulates per sample). */
#define REF_RING      1024
#define REF_MASK      (REF_RING - 1)

/*
 * Fixed-point NLMS. The ESP32-C6 is rv32imac -- no FPU -- so anything
 * per-sample has to be integer, the same constraint that shaped tones.c's
 * oscillator and the DTMF Goertzel detector.
 *
 * Weights are Q15. The textbook update is
 *     w[i] += mu * e * x[i] / P      (P = energy in the tap window)
 * which as written needs a 64-bit multiply and divide PER TAP. Instead the
 * sample-dependent part is folded into one scalar computed once per sample:
 *     g = (e << STEP_SHIFT) / P            <- via a cached reciprocal of P
 *     w[i] += (g * x[i]) >> DELTA_SHIFT    <- pure 32-bit in the tap loop
 * g is clamped to int16 range so `g * x[i]` cannot overflow int32.
 *
 * DELTA_SHIFT = STEP_SHIFT - 15 + MU_SHIFT reconciles the Q15 weight scaling
 * with the step size mu = 2^-MU_SHIFT.
 */
#define STEP_SHIFT   31
#define MU_SHIFT      2            /* mu = 1/4 -- converges in well under a second
                                    * at 8 kHz while staying stable on speech */
#define DELTA_SHIFT  (STEP_SHIFT - 15 + MU_SHIFT)

/* Below this the far end is effectively silent: there is no echo to learn
 * from, and normalizing by a near-zero energy would make the step explode. */
#define XPOW_FLOOR   ((int64_t)AEC_TAPS * 64)

/* Weight magnitude ceiling (Q15). Coefficients well past unity mean the
 * filter is diverging, not modelling. */
#define W_LIMIT      (1 << 17)

/*
 * Double-talk (someone talking on this end while the far end talks too).
 * Adapting on near-end speech drags the filter away from the real echo path,
 * so adaptation stops while it lasts. The test: near-end power more than
 * DT_MARGIN times the echo this line's path would make from the reference
 * (ref power times the path gain, `erl`). The path gain isn't known up front
 * and differs a lot between phones -- a poorly matched phone can leak only
 * 6 dB down -- so it starts at 0 dB (permissive) and then follows the
 * filter's own estimate once it is cancelling.
 *
 * erl is Q10 power gain: 1024 = 0 dB, ERL_MIN 4 = -24 dB.
 */
#define DT_MARGIN    4                     /* 6 dB above the expected echo */
#define ERL_ONE      1024
#define ERL_MIN      4
#define DT_HANG_SAMP (AEC_RATE_HZ * 40 / 1000)  /* stay frozen 40 ms after it ends */

/* Residual echo suppression: once the filter is cancelling and only the far
 * end is talking, what's left is residual echo, so it is turned down this
 * much (Q15, about -10 dB). Any near-end speech opens it again at once. */
#define NLP_GAIN     10362
#define NLP_ONE      32768

/* Processed in chunks of at most this many samples (aec_process takes any n). */
#define CHUNK_MAX    160

/* The big per-line buffers (about 6.6 KB each), allocated the first time a
 * line's AEC is turned on and kept until reboot: aec_process() runs on the
 * audio task, so freeing them on "off" could pull them out from under it.
 * Most boards never turn AEC on and never pay for them. */
typedef struct {
    /* Every sample is written twice, REF_RING apart, so any tap window is one
     * contiguous run: the hot loops walk a pointer instead of masking each index. */
    int16_t  ring[2 * REF_RING];
    int32_t  wts[AEC_TAPS];   /* Q15 adaptive weights */
    int32_t  good[AEC_TAPS];  /* last weights seen cancelling well: restored on divergence */
} aec_bufs_t;

typedef struct {
    bool     enabled;        /* only ever true once b is allocated */
    bool     in_use;         /* audio.c is running it: a call reads the output */
    uint32_t delay_ms;
    uint32_t delay_samp;

    aec_bufs_t *b;
    uint32_t w_idx;          /* next ring write position */
    int64_t  xpow;           /* running energy of the tap window */

    int32_t  erl;            /* echo path power gain, Q10 (see DT_MARGIN) */
    uint32_t hang;           /* samples left to stay frozen after double-talk */
    int32_t  nlp;            /* current suppression gain, Q15 */
    bool     good_valid;
    uint8_t  bad_blocks;     /* consecutive chunks where the output was louder than the input */

    /* rolling stats, reset when read */
    int64_t  e_near;
    int64_t  e_out;
    uint32_t blocks;
    uint32_t blocks_frozen;
    bool     converged;
    int64_t  t_sum_us;       /* processing time, for aec_get_status */
    uint32_t t_calls;
    uint32_t t_max_us;
} aec_line_t;

static aec_line_t s_l[NLINES];

#if CONFIG_PM_ENABLE
/* Held while any line's canceller is on. The filter is about 5M multiply-adds
 * a second on the audio task; with the CPU slowed to 80 MHz (Settings ->
 * Hardware, idle power) the audio frame overran and the earpiece audio
 * distorted, dial tone included. */
static esp_pm_lock_handle_t s_pm_lock;
#endif

static void update_pm_lock(void)
{
#if CONFIG_PM_ENABLE
    static bool held;
    bool want = false;
    for (int i = 0; i < NLINES; i++) want |= s_l[i].enabled && s_l[i].in_use;
    if (!s_pm_lock || want == held) return;
    if (want) esp_pm_lock_acquire(s_pm_lock);
    else esp_pm_lock_release(s_pm_lock);
    held = want;
#endif
}

static inline bool line_ok(int line) { return line >= 0 && line < NLINES; }

static void reset_locked(aec_line_t *a)
{
    if (a->b) memset(a->b, 0, sizeof(*a->b));
    a->w_idx = 0;
    a->xpow = 0;
    a->erl = ERL_ONE;
    a->hang = 0;
    a->nlp = NLP_ONE;
    a->good_valid = false;
    a->bad_blocks = 0;
    a->e_near = a->e_out = 0;
    a->blocks = a->blocks_frozen = 0;
    a->converged = false;
    a->t_sum_us = 0;
    a->t_calls = a->t_max_us = 0;
}

esp_err_t aec_init(void)
{
#if CONFIG_PM_ENABLE
    if (!s_pm_lock && esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "aec", &s_pm_lock) != ESP_OK)
        ESP_LOGW(TAG, "no PM lock: the canceller may overrun with the CPU slowed");
#endif
    for (int i = 0; i < NLINES; i++) {
        s_l[i].enabled = false;
        /* Bulk delay is a per-device property (each board's own I2S/codec/
         * acoustic path timing, measured via `echoprobe`) -- one firmware
         * image serves every board of a type, so it can't be a single
         * compile-time constant. board_aec_delay_get() returns whatever was
         * persisted via `aec delay <ms> [line]` or a completed `aec sweep`,
         * falling back to AEC_DEFAULT_DELAY_MS if nothing's been set yet. */
        uint32_t ms = board_aec_delay_get(i, AEC_DEFAULT_DELAY_MS);
        if (ms > AEC_MAX_DELAY_MS) ms = AEC_DEFAULT_DELAY_MS; /* guard a corrupt/stale NVS value */
        s_l[i].delay_ms = ms;
        s_l[i].delay_samp = ms * AEC_RATE_HZ / 1000;
        reset_locked(&s_l[i]);
    }
    /* Never saved (a new board): ON, at the default delay. A saved Off stays off.
     * A board confirmed as 1-line skips line 2: its buffers would never be used
     * and cost RAM the board needs for TLS. */
    int lines = (board_hw_config_is_set() && board_hw_config_get().num_lines == 1) ? 1 : NLINES;
    for (int i = 0; i < lines; i++) {
        uint8_t on = board_aec_on_get(i);
        if (on == AEC_SAVE_VERSION || on == BOARD_AEC_ON_UNSET) aec_set_enabled(i, true);
    }
    return ESP_OK;
}

void aec_reset(int line)
{
    if (!line_ok(line)) return;
    reset_locked(&s_l[line]);
}

void aec_set_enabled(int line, bool on)
{
    if (!line_ok(line)) return;
    if (s_l[line].enabled == on) return;
    if (on && !s_l[line].b) {
        s_l[line].b = calloc(1, sizeof(aec_bufs_t));
        if (!s_l[line].b) {
            ESP_LOGW(TAG, "line %d: AEC not enabled: no memory for its buffers", line);
            return;
        }
    }
    /* Always start from zero weights: state adapted during a previous call
     * (different handset position, different far end) is worse than nothing. */
    reset_locked(&s_l[line]);
    s_l[line].enabled = on;
    update_pm_lock();
    ESP_LOGI(TAG, "line %d: AEC %s (delay %u ms, %d taps)",
             line, on ? "on" : "off", (unsigned)s_l[line].delay_ms, AEC_TAPS);
}

bool aec_is_enabled(int line) { return line_ok(line) && s_l[line].enabled; }

static bool s_released[NLINES];   /* lines aec_release_buffers() switched off, to be switched back on */

bool aec_release_buffers(void)
{
    bool cand[NLINES] = { false };
    bool any = false;
    for (int i = 0; i < NLINES; i++) {
        if (!s_l[i].b || s_l[i].in_use || s_released[i]) continue;
        s_released[i] = s_l[i].enabled;      /* remembered: only a line that was on is turned back on */
        s_l[i].enabled = false;              /* the audio task stops calling aec_process() for it ... */
        cand[i] = true;
        any = true;
    }
    if (!any) return false;
    update_pm_lock();
    vTaskDelay(pdMS_TO_TICKS(40));           /* ... and a frame already under way (10 ms) finishes */
    size_t freed = 0;
    for (int i = 0; i < NLINES; i++) {
        if (!cand[i]) continue;
        free(s_l[i].b);
        s_l[i].b = NULL;
        freed += sizeof(aec_bufs_t);
    }
    ESP_LOGI(TAG, "released %u bytes of echo-canceller buffers for now", (unsigned)freed);
    return true;
}

static esp_timer_handle_t s_retry_timer;

static void restore_retry_cb(void *arg)
{
    (void)arg;
    aec_restore_buffers();
}

void aec_restore_buffers(void)
{
    bool again = false;
    for (int i = 0; i < NLINES; i++) {
        if (!s_released[i]) continue;
        aec_set_enabled(i, true);            /* allocates again; logs if it can't */
        if (s_l[i].enabled) s_released[i] = false;
        else again = true;                   /* memory still short: try again shortly */
    }
    /* Without this a line whose buffers couldn't come back stayed without echo
     * cancellation until the next restart. */
    if (again) {
        if (!s_retry_timer) {
            const esp_timer_create_args_t a = { .callback = restore_retry_cb, .name = "aec_retry" };
            if (esp_timer_create(&a, &s_retry_timer) != ESP_OK) return;
        }
        if (!esp_timer_is_active(s_retry_timer)) esp_timer_start_once(s_retry_timer, 10 * 1000000ULL);
    }
}

void aec_set_in_use(int line, bool in_use)
{
    if (!line_ok(line) || s_l[line].in_use == in_use) return;
    s_l[line].in_use = in_use;
    update_pm_lock();
}

esp_err_t aec_set_delay_ms(int line, uint32_t ms)
{
    if (!line_ok(line) || ms > AEC_MAX_DELAY_MS) return ESP_ERR_INVALID_ARG;
    uint32_t samp = ms * AEC_RATE_HZ / 1000;
    if (samp + AEC_TAPS + 1 >= REF_RING) return ESP_ERR_INVALID_ARG;
    s_l[line].delay_ms = ms;
    s_l[line].delay_samp = samp;
    reset_locked(&s_l[line]); /* weights were fitted to the old alignment */
    ESP_LOGI(TAG, "line %d: AEC bulk delay %u ms (%u samples)",
             line, (unsigned)ms, (unsigned)samp);
    return ESP_OK;
}

static void process_chunk(aec_line_t *a, const int16_t *ref, const int16_t *near,
                          int16_t *out, size_t n)
{
    int16_t *ring = a->b->ring;
    int32_t *wts = a->b->wts;
    const uint32_t D = a->delay_samp;

    /* Kept so a chunk the filter made worse can go out untouched (out may alias near). */
    int16_t in[CHUNK_MAX];
    memcpy(in, near, n * sizeof(int16_t));

    /* Decide double-talk BEFORE adapting on this chunk, from its near-end
     * power against the expected echo: ref power over the tap window times
     * the path gain. Compared as per-sample averages:
     *   near/n > DT_MARGIN * erl/ERL_ONE * xpow/TAPS              */
    int64_t blk_near = 0;
    for (size_t k = 0; k < n; k++) blk_near += (int64_t)in[k] * in[k];
    const int64_t ref_win = a->xpow;
    const bool far_active = ref_win > XPOW_FLOOR;
    bool dt = far_active &&
              blk_near * AEC_TAPS * ERL_ONE > (int64_t)DT_MARGIN * a->erl * ref_win * (int64_t)n;
    if (dt) a->hang = DT_HANG_SAMP;
    const bool adapt = far_active && !dt && a->hang == 0;
    a->hang = a->hang > n ? a->hang - (uint32_t)n : 0;

    int64_t blk_out = 0, blk_y = 0;
    /* 1/xpow, refreshed only when xpow has moved by more than about 1/8:
     * a 64-bit divide per sample was a large share of the filter's cost. */
    int64_t inv_for = -1, inv = 0;

    for (size_t k = 0; k < n; k++) {
        /* Push this playout sample (twice, see aec_bufs_t), then advance. */
        uint32_t wi = a->w_idx & REF_MASK;
        ring[wi] = ref[k];
        ring[wi + REF_RING] = ref[k];
        a->w_idx++;

        /* Sample aligned with near[k] sits D back from the newest. */
        const uint32_t base = a->w_idx - 1 - D;

        /* Slide the tap-window energy: one sample in, one out. O(1) rather
         * than re-summing AEC_TAPS values every sample. */
        int32_t x_in  = ring[base & REF_MASK];
        int32_t x_out = ring[(base - AEC_TAPS) & REF_MASK];
        a->xpow += (int64_t)x_in * x_in - (int64_t)x_out * x_out;
        if (a->xpow < 0) a->xpow = 0; /* guard against rounding drift */

        /* The window, oldest first: x[AEC_TAPS-1] is the aligned sample, and
         * wts[] is stored in the same order. */
        const int16_t *x = &ring[(base - (AEC_TAPS - 1)) & REF_MASK];

        /* y = w . x  (Q15 weights) */
        int64_t acc = 0;
        for (int i = 0; i < AEC_TAPS; i++) acc += (int64_t)wts[i] * x[i];
        int32_t y = (int32_t)(acc >> 15);

        int32_t e = (int32_t)in[k] - y;
        if (e > 32767) e = 32767;
        else if (e < -32768) e = -32768;

        blk_out += (int64_t)e * e;
        blk_y   += (int64_t)y * y;
        out[k] = (int16_t)e;

        if (adapt && a->xpow > XPOW_FLOOR) {
            if (inv_for < 0 || a->xpow > inv_for + (inv_for >> 3) || a->xpow < inv_for - (inv_for >> 3)) {
                inv_for = a->xpow;
                inv = ((int64_t)1 << 62) / inv_for;       /* Q62 reciprocal */
            }
            /* g = (e << STEP_SHIFT) / xpow, as e * inv >> (62 - STEP_SHIFT).
             * |e| < 2^15 and inv < 2^62 / XPOW_FLOOR < 2^48, so no overflow. */
            int64_t g64 = ((int64_t)e * inv) >> (62 - STEP_SHIFT);
            if (g64 > 32767) g64 = 32767;
            else if (g64 < -32767) g64 = -32767;
            int32_t g = (int32_t)g64;
            if (g) {
                for (int i = 0; i < AEC_TAPS; i++) {
                    /* Rounded, not truncated: an arithmetic shift rounds toward
                     * minus infinity, which drifts every weight negative. */
                    int32_t w = wts[i] + ((g * x[i] + (1 << (DELTA_SHIFT - 1))) >> DELTA_SHIFT);
                    if (w > W_LIMIT) w = W_LIMIT;
                    else if (w < -W_LIMIT) w = -W_LIMIT;
                    wts[i] = w;
                }
            }
        }
    }

    /* Never make it worse: a chunk that came out louder than it went in goes
     * out as it was. Three in a row with no near-end speech to blame means
     * the filter has wandered off: back to the last weights that worked. */
    bool worse = blk_near > (int64_t)n * 16 && blk_out > blk_near + blk_near / 4;
    if (worse) {
        memcpy(out, in, n * sizeof(int16_t));
        if (!dt && ++a->bad_blocks >= 3) {
            if (a->good_valid) memcpy(wts, a->b->good, sizeof(a->b->good));
            else memset(wts, 0, sizeof(a->b->good));
            a->bad_blocks = 0;
            a->erl = ERL_ONE;
        }
        a->nlp = NLP_ONE;
    } else {
        a->bad_blocks = 0;
    }

    bool cancelling = far_active && !dt && !worse && blk_near > 0 && blk_out * 2 < blk_near;
    if (cancelling) {
        a->converged = true;
        if (blk_out * 4 < blk_near) {
            memcpy(a->b->good, wts, sizeof(a->b->good));
            a->good_valid = true;
        }
        /* Path gain from the filter's own echo estimate: y power against the
         * ref power that produced it, smoothed over about 8 chunks. */
        if (ref_win > 0) {
            int64_t m = blk_y * AEC_TAPS * ERL_ONE / (ref_win * (int64_t)n);
            if (m < ERL_MIN) m = ERL_MIN;
            if (m > 4 * ERL_ONE) m = 4 * ERL_ONE;
            a->erl += (int32_t)((m - a->erl) / 8);
            if (a->erl < ERL_MIN) a->erl = ERL_MIN;
        }
    }

    /* Residual echo suppression, ramped across the chunk so it never clicks:
     * down while the residual is well under the echo it replaced and nobody
     * here is talking, straight back up otherwise. */
    if (!worse) {
        int32_t target = (cancelling && a->hang == 0 && blk_out * 4 < blk_y) ? NLP_GAIN : NLP_ONE;
        int32_t from = a->nlp;
        int32_t to = target < from ? from + (target - from) / 4 : target;
        if (from != NLP_ONE || to != NLP_ONE) {
            for (size_t k = 0; k < n; k++) {
                int32_t gk = from + (int32_t)(((int64_t)(to - from) * (int64_t)(k + 1)) / (int64_t)n);
                out[k] = (int16_t)(((int32_t)out[k] * gk) >> 15);
            }
        }
        a->nlp = to;
    }

    /* Stats the console and web UI report: only while the far end talks,
     * since there's nothing to cancel otherwise. */
    if (far_active) {
        a->blocks++;
        if (!adapt) a->blocks_frozen++;
        if (!dt) {
            a->e_near += blk_near;
            a->e_out  += blk_out;
        }
    }
}

void aec_process(int line, const int16_t *ref, const int16_t *near,
                 int16_t *out, size_t n)
{
    if (!line_ok(line)) return;
    aec_line_t *a = &s_l[line];
    if (!a->enabled || !a->b) {
        if (out != near) memcpy(out, near, n * sizeof(int16_t));
        return;
    }
    int64_t t0 = esp_timer_get_time();
    while (n) {
        size_t c = n > CHUNK_MAX ? CHUNK_MAX : n;
        process_chunk(a, ref, near, out, c);
        ref += c; near += c; out += c; n -= c;
    }
    uint32_t dt_us = (uint32_t)(esp_timer_get_time() - t0);
    a->t_sum_us += dt_us;
    a->t_calls++;
    if (dt_us > a->t_max_us) a->t_max_us = dt_us;
}

void aec_get_status(int line, aec_status_t *st)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
    if (!line_ok(line)) return;
    aec_line_t *a = &s_l[line];

    st->enabled = a->enabled;
    st->delay_ms = a->delay_ms;
    st->converged = a->converged;
    st->freeze_pct = a->blocks ? (int)((a->blocks_frozen * 100) / a->blocks) : 0;

    /* ERLE = 10*log10(near/out), integer-only: count halvings, then refine.
     * Not called per sample, but there is still no FPU, so no log10f(). */
    st->erle_db = 0;
    if (a->e_out > 0 && a->e_near > a->e_out) {
        int64_t ratio = a->e_near / a->e_out;
        int db = 0;
        while (ratio >= 10 && db < 60) { ratio /= 10; db += 10; }
        /* ratio now 1..9 -- approximate the remainder (10*log10 of 1..9) */
        static const int frac[10] = { 0, 0, 3, 4, 6, 6, 7, 8, 9, 9 };
        db += frac[ratio < 10 ? (int)ratio : 9];
        st->erle_db = db;
    }

    /* Stats are windowed, not lifetime: reset on read so a fresh `aec status`
     * reflects the last stretch of the call rather than being dominated by
     * whatever happened during initial convergence. */
    st->avg_us = a->t_calls ? (uint32_t)(a->t_sum_us / a->t_calls) : 0;
    st->max_us = a->t_max_us;
    a->e_near = a->e_out = 0;
    a->blocks = a->blocks_frozen = 0;
    a->t_sum_us = 0;
    a->t_calls = a->t_max_us = 0;
}

/* ---- memory-heavy jobs (see aec.h) ---- */
static portMUX_TYPE s_job_mux = portMUX_INITIALIZER_UNLOCKED;
static int      s_jobs;
static uint32_t s_low_outside = UINT32_MAX;   /* lowest point known to be outside a job */
static uint32_t s_low_excused;                /* the since-boot minimum a job set, 0 = none */

void mem_job_begin(void)
{
    uint32_t m = esp_get_minimum_free_heap_size();
    portENTER_CRITICAL(&s_job_mux);
    if (s_jobs++ == 0 && m != s_low_excused) s_low_outside = m;   /* fell further since the last job: real */
    portEXIT_CRITICAL(&s_job_mux);
}

void mem_job_end(void)
{
    uint32_t m = esp_get_minimum_free_heap_size();
    portENTER_CRITICAL(&s_job_mux);
    if (s_jobs > 0 && --s_jobs == 0 && m < s_low_outside) s_low_excused = m;
    portEXIT_CRITICAL(&s_job_mux);
}

bool mem_job_active(void) { return s_jobs > 0; }

#define TLS_ROOMY_FREE (52 * 1024)   /* a TLS handshake's 45 KB and some to spare */
#define TLS_WAIT_MS    3000
static TaskHandle_t volatile s_page_task;   /* the task sending a web page, NULL = none */
static _Atomic int s_tls_up;

void mem_page_busy(bool busy) { s_page_task = busy ? xTaskGetCurrentTaskHandle() : NULL; }

void mem_tls_begin(void)
{
    for (int t = 0; t < TLS_WAIT_MS && esp_get_free_heap_size() < TLS_ROOMY_FREE; t += 20) {
        TaskHandle_t p = s_page_task;
        if (!p || p == xTaskGetCurrentTaskHandle()) break;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    atomic_fetch_add(&s_tls_up, 1);
}

void mem_tls_end(void) { atomic_fetch_sub(&s_tls_up, 1); }

bool mem_tls_in_the_way(void) { return atomic_load(&s_tls_up) > 0 && esp_get_free_heap_size() < TLS_ROOMY_FREE; }

static _Atomic(SemaphoreHandle_t) s_net_mu;

static volatile bool       s_hold;
static volatile TickType_t s_hold_until;

void net_job_hold(uint32_t ms)
{
    s_hold_until = xTaskGetTickCount() + pdMS_TO_TICKS(ms);
    s_hold = true;
}

static bool net_job_held(void)
{
    if (s_hold && (int32_t)(s_hold_until - xTaskGetTickCount()) <= 0) s_hold = false;
    return s_hold;
}

bool net_job_begin(uint32_t wait_ms)
{
    SemaphoreHandle_t mu = atomic_load(&s_net_mu);
    if (!mu) {
        SemaphoreHandle_t mine = xSemaphoreCreateRecursiveMutex(), none = NULL;
        if (!mine) return false;
        if (atomic_compare_exchange_strong(&s_net_mu, &none, mine)) mu = mine;
        else { vSemaphoreDelete(mine); mu = none; }   /* another task made it first */
    }
    if (xSemaphoreGetMutexHolder(mu) == xTaskGetCurrentTaskHandle())   /* nested: already ours */
        return xSemaphoreTakeRecursive(mu, 0) == pdTRUE;
    TickType_t start = xTaskGetTickCount(), wait = pdMS_TO_TICKS(wait_ms);
    for (;;) {
        TickType_t spent = xTaskGetTickCount() - start;
        if (xSemaphoreTakeRecursive(mu, spent < wait ? wait - spent : 0) != pdTRUE) return false;
        if (!net_job_held()) return true;
        xSemaphoreGiveRecursive(mu);
        if (xTaskGetTickCount() - start >= wait) return false;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

void net_job_end(void) { xSemaphoreGiveRecursive(atomic_load(&s_net_mu)); }

uint32_t mem_low_point(void)
{
    uint32_t m = esp_get_minimum_free_heap_size();
    if (s_jobs > 0 || (s_low_excused && m == s_low_excused)) return s_low_outside;
    return m;
}
