#include "audio.h"
#include "board_pins.h"
#include "dtmf.h"
#include "aec.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "driver/i2s_std.h"
#include "esp_attr.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>

static const char *TAG = "audio";

typedef enum {
    SRC_SILENCE = 0,
    SRC_TONE,
    SRC_DTMF,
    SRC_BRIDGE,
    SRC_EXTERNAL,
} tx_src_t;

typedef struct {
    tx_src_t        src;
    progress_tone_t prog;     /* SRC_TONE */
    tone_osc_t      dtmf;     /* SRC_DTMF */
    uint32_t        dtmf_left;/* samples remaining in DTMF burst */
    int             bridge_from;
    StreamBufferHandle_t ext; /* SRC_EXTERNAL downlink */
    audio_tx_overlay_fn overlay; /* see audio_set_tx_overlay() */
    void           *overlay_ctx;

    audio_rx_tap_fn rx_tap;
    void           *rx_ctx;
    audio_rx_tap_fn diag_tap; /* second, independent slot -- see audio_add_diag_tap() */
    void           *diag_ctx;
    audio_rx_tap_fn downlink_tap; /* see audio_add_downlink_tap() */
    void           *downlink_ctx;
    audio_rx_tap_fn extwrite_tap; /* see audio_add_extwrite_tap() */
    void           *extwrite_ctx;
    StreamBufferHandle_t rx;  /* uplink capture for voip/record */
    uint16_t        rx_level;
    uint16_t        tx_level;  /* RMS of the latest TX (earpiece) frame, see audio_tx_level() */
    /* AEC path: 8 kHz echo-cancelled uplink, fed only while the canceller is
     * enabled. Kept separate from `rx` above so the 48 kHz raw capture stays
     * exactly that -- recorder/diag taps/echoprobe must keep seeing the true
     * uncancelled mic signal, or they'd be measuring the canceller instead of
     * the hardware. */
    StreamBufferHandle_t aec_out;
    int32_t         dec_ref_acc, dec_near_acc; /* 48k->8k decimation accumulators */
    uint32_t        dec_n;
    volatile bool   inject_uplink; /* see audio_set_uplink_inject() */
    /* Voice effect (audio_set_voice_fx()): fx_down shapes what this line's
     * earpiece hears from a bridge/VoIP peer; fx_up/fx_up8 shape the uplink
     * VoIP reads (48 kHz raw or 8 kHz echo-cancelled). Allocated when an
     * effect is turned on; when it's turned off (every call end does that)
     * fx_release asks the audio task to free them between frames, see
     * fx_release_pending(). */
    voice_fx_t        fx;
    bool              fx_release;
    voice_fx_state_t *fx_down, *fx_up, *fx_up8;   /* all run at 8 kHz, see fx_at_8k() */
    int16_t           fx_down_prev, fx_up_prev;   /* fx_at_8k()'s upsampler, per stream */
    /* When something (the VoIP RTP task, the recorder) last asked for this
     * line's uplink. The uplink effect costs as much as the downlink one
     * (~2 ms of every 10 ms frame for pitch effects), so on a call between two
     * local phones, where nobody reads the uplink, it's skipped. */
    volatile int64_t uplink_read_us;
    volatile int64_t aec_read_us;    /* last audio_aec_read(): a call is taking the cancelled uplink */
    /* Frames of external audio (VoIP, player) the engine had to fill with
     * silence because the source hadn't delivered in time; see audio_ext_underruns(). */
    volatile uint32_t ext_underruns;
} line_t;

static line_t s_line[AUDIO_NUM_LINES];
static int16_t *s_rx_mono[AUDIO_NUM_LINES]; /* last RX frame, for bridge */
static int16_t *s_fx_tmp[AUDIO_NUM_LINES];  /* uplink copy for the voice effect */

static i2s_chan_handle_t s_tx, s_rx;

/* Runs a voice effect on a 48 kHz frame at 8 kHz: averages each group of 6
 * samples down, runs the effect, interpolates back up. A call carries nothing
 * above 4 kHz, the effects (robot's FFT, the pitch splicer's correlation
 * search) are sized for 8 kHz, and it's a sixth of the work: at 48 kHz the
 * pitch effects took ~2 ms of each 10 ms frame per stream, and a VoIP call with
 * echo cancellation could run out of time and drop audio. */
static void fx_at_8k(voice_fx_state_t *st, voice_fx_t fx, int16_t *x, size_t n, int16_t *prev,
                     uint32_t sr)
{
    if (!st || fx == VOICE_FX_NONE) return;
    uint32_t dec = sr >= 8000 ? sr / 8000 : 1;
    if (dec <= 1) { voice_fx_process(st, fx, x, n); return; }
    int16_t y[160];
    size_t m = n / dec;
    if (m > 160) m = 160;
    for (size_t i = 0; i < m; i++) {
        int32_t acc = 0;
        for (uint32_t k = 0; k < dec; k++) acc += x[i * dec + k];
        y[i] = (int16_t)(acc / (int32_t)dec);
    }
    voice_fx_process(st, fx, y, m);
    int32_t p = *prev;
    for (size_t i = 0; i < m; i++) {
        for (uint32_t k = 0; k < dec; k++)
            x[i * dec + k] = (int16_t)(p + (int32_t)(y[i] - p) * (int32_t)(k + 1) / (int32_t)dec);
        p = y[i];
    }
    *prev = (int16_t)p;
}
static uint32_t s_sr = 48000;
static size_t   s_frame = 480;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_task;
#define AUDIO_DMA_FRAMES 180    /* per I2S DMA buffer: 3.75 ms at 48 kHz, see audio_init() */

/* Missed deadlines (audio_timing()). The I2S driver hands each played DMA
 * buffer back through a queue; when that queue fills, audio_task hasn't
 * written for a whole ring's worth, so the DMA replays stale audio: a pop
 * in the earpiece. The RX side is the same in reverse: mic audio dropped. */
static volatile bool     s_tx_primed;   /* false from resume until the first write */
static volatile uint32_t s_tx_underflows, s_rx_overflows, s_aec_drops;
static volatile uint32_t s_work_max_us;

static bool IRAM_ATTR on_tx_q_ovf(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx)
{
    if (s_tx_primed) s_tx_underflows++;
    return false;
}

static bool IRAM_ATTR on_rx_q_ovf(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx)
{
    s_rx_overflows++;
    return false;
}

/* The echo canceller runs on its own task. It takes about half of each
 * 10 ms frame and sometimes more than all of it; inside audio_task that
 * starved the 15 ms TX ring and popped (s_tx_underflows). audio_task now
 * only decimates and queues each block, with the reference and the mic
 * still taken in the same iteration, so the alignment aec_set_delay_ms()
 * compensates is unchanged. The uplink gets its block a few ms later. */
typedef struct {
    uint8_t  line;
    uint8_t  inject;            /* answering machine: TX is the uplink, don't cancel */
    uint16_t m;
    int16_t  ref[AUDIO_AEC_BLOCK];
    int16_t  near[AUDIO_AEC_BLOCK];
} aec_job_t;
#define AEC_QUEUE_LEN 3         /* 30 ms of slack before a block is passed through uncancelled */
#define AEC_STACK     3072
static QueueHandle_t s_aec_q;
static TaskHandle_t  s_aec_task;
static bool          s_aec_start_failed;
static void aec_task(void *arg);

/* About 4.5 KB of heap (stack + queue), so only made the first time a call
 * actually runs the canceller, and kept after: a board with echo
 * cancellation off never pays it. Not freed after a call either, since
 * re-making it every call would fragment the heap. */
static bool aec_task_start(void)
{
    if (s_aec_q) return true;
    if (s_aec_start_failed) return false;
    QueueHandle_t q = xQueueCreate(AEC_QUEUE_LEN, sizeof(aec_job_t));
    if (q) {
        s_aec_q = q;
        if (xTaskCreate(aec_task, "aec", AEC_STACK, NULL,
                        configMAX_PRIORITIES - 4, &s_aec_task) == pdPASS) {
            ESP_LOGI(TAG, "echo canceller task started (%u bytes of heap left)",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
            return true;
        }
        s_aec_q = NULL;
        vQueueDelete(q);
    }
    s_aec_start_failed = true;   /* don't retry every 10 ms */
    ESP_LOGE(TAG, "no memory for the echo canceller task: calls go out uncancelled");
    return false;
}

/* Test-only digital loopback: when on, the RX processing chain (level meter,
 * DTMF detector tap, rx stream buffer) is fed the TX we just synthesized
 * instead of the codec's real ADC input -- so an automated test can play a
 * tone/DTMF/clip and confirm it's actually produced and detectable, without
 * a physical handset. This is a DSP-domain loopback (TX buffer -> RX
 * processing); it does NOT exercise the analog codec I/O, which is what the
 * mic->speaker `loopback` command + a listen are for. */
static volatile bool s_test_loopback;

/* Idle pause (see audio_allow_pause()). The task normally runs a full
 * read-process-write cycle every 10ms forever, even with every phone hung up
 * -- the biggest steady CPU load on the board. When the layer above says all
 * lines are idle AND nothing has touched audio for AUDIO_PAUSE_AFTER_MS, the
 * task disables both I2S channels and sleeps. Anything that wants audio
 * wakes it through audio_wake(), called from every setter that starts a
 * source/tap and from audio_rx_read(), so tools that use audio with the
 * phones on-hook (bring-up `tone`, `capture`, test loopback, the web UI's
 * test recording) keep working without knowing any of this exists. */
#define AUDIO_PAUSE_AFTER_MS 2000
static volatile bool    s_allow_pause;
static volatile bool    s_paused;
static volatile int64_t s_last_use_us;   /* last time something asked for audio */

static void audio_wake(void)
{
    s_last_use_us = esp_timer_get_time();
    if (s_paused && s_task) xTaskNotifyGive(s_task);
}

uint32_t audio_sample_rate(void) { return s_sr; }

/* ---- source setters (short critical sections) ---- */
void audio_tx_silence(int line)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    portENTER_CRITICAL(&s_mux);
    s_line[line].src = SRC_SILENCE;
    portEXIT_CRITICAL(&s_mux);
}

void audio_tx_tone(int line, call_progress_t tone)
{
    audio_wake();
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    progress_tone_t p;
    progress_tone_start(&p, s_sr, tone);
    portENTER_CRITICAL(&s_mux);
    s_line[line].prog = p;
    s_line[line].src = SRC_TONE;
    portEXIT_CRITICAL(&s_mux);
}

void audio_tx_dtmf(int line, char key, uint32_t ms)
{
    audio_wake();
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    tone_osc_t o;
    if (!dtmf_make_osc(&o, s_sr, key, 0.5f)) return;
    uint32_t n = (uint32_t)((uint64_t)ms * s_sr / 1000);
    portENTER_CRITICAL(&s_mux);
    s_line[line].dtmf = o;
    s_line[line].dtmf_left = n;
    s_line[line].src = SRC_DTMF;
    portEXIT_CRITICAL(&s_mux);
}

void audio_tx_burst(int line, float f1, float f2, float amp, uint32_t ms)
{
    audio_wake();
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    tone_osc_t o;
    tone_osc_init(&o, s_sr, f1, f2, amp);
    uint32_t n = (uint32_t)((uint64_t)ms * s_sr / 1000);
    portENTER_CRITICAL(&s_mux);
    s_line[line].dtmf = o;
    s_line[line].dtmf_left = n;
    s_line[line].src = SRC_DTMF;
    portEXIT_CRITICAL(&s_mux);
}

void audio_tx_bridge(int line, int from_line, bool enable)
{
    if (enable) audio_wake();
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    portENTER_CRITICAL(&s_mux);
    if (enable) {
        s_line[line].bridge_from = from_line;
        s_line[line].src = SRC_BRIDGE;
    } else if (s_line[line].src == SRC_BRIDGE) {
        s_line[line].src = SRC_SILENCE;
    }
    portEXIT_CRITICAL(&s_mux);
}

/* Held while something outside the audio task reads the effect states
 * (audio_voice_fx_stats()) and while the audio task frees them. */
static StaticSemaphore_t s_fx_mtx_buf;
static SemaphoreHandle_t s_fx_mtx;   /* created in audio_init() */

/* Audio task only, between frames (nothing else processes the states): free
 * the effect states of lines whose effect was turned off, about 10 KB per
 * line. Skips a round if a stats reader holds the mutex. */
static void fx_release_pending(void)
{
    for (int line = 0; line < AUDIO_NUM_LINES; line++) {
        if (!s_line[line].fx_release) continue;
        if (!s_fx_mtx || xSemaphoreTake(s_fx_mtx, 0) != pdTRUE) return;
        voice_fx_state_t *d = NULL, *u = NULL, *u8 = NULL;
        portENTER_CRITICAL(&s_mux);
        line_t *l = &s_line[line];
        if (l->fx_release && l->fx == VOICE_FX_NONE) {
            d = l->fx_down; u = l->fx_up; u8 = l->fx_up8;
            l->fx_down = l->fx_up = l->fx_up8 = NULL;
            l->fx_down_prev = l->fx_up_prev = 0;
        }
        l->fx_release = false;
        portEXIT_CRITICAL(&s_mux);
        voice_fx_destroy(d);
        voice_fx_destroy(u);
        voice_fx_destroy(u8);
        xSemaphoreGive(s_fx_mtx);
        if (d) ESP_LOGI(TAG, "line %d: voice effect off, memory freed", line);
    }
}

esp_err_t audio_set_voice_fx(int line, voice_fx_t fx)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return ESP_ERR_INVALID_ARG;
    line_t *l = &s_line[line];
    if (fx != VOICE_FX_NONE && !l->fx_down) {
        voice_fx_state_t *down = voice_fx_create(8000);
        voice_fx_state_t *up   = voice_fx_create(8000);
        voice_fx_state_t *up8  = voice_fx_create(8000);
        if (!down || !up || !up8) {
            voice_fx_destroy(down);
            voice_fx_destroy(up);
            voice_fx_destroy(up8);
            return ESP_ERR_NO_MEM;
        }
        portENTER_CRITICAL(&s_mux);
        l->fx_down = down;
        l->fx_up = up;
        l->fx_up8 = up8;
        portEXIT_CRITICAL(&s_mux);
    }
    portENTER_CRITICAL(&s_mux);
    l->fx = fx;
    l->fx_release = (fx == VOICE_FX_NONE && l->fx_down);
    portEXIT_CRITICAL(&s_mux);
    if (l->fx_release && s_paused && s_task) xTaskNotifyGive(s_task);   /* free it now, not in 0.5 s */
    return ESP_OK;
}

void audio_voice_fx_stats(int line, bool downlink, voice_fx_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    if (!s_fx_mtx) return;
    xSemaphoreTake(s_fx_mtx, portMAX_DELAY);
    if (downlink) {
        voice_fx_take_stats(s_line[line].fx_down, out);
    } else {
        /* The uplink effect runs on the echo-cancelled 8 kHz stream when a
         * call reads that, otherwise on the plain one: report whichever ran. */
        voice_fx_stats_t a, b;
        voice_fx_take_stats(s_line[line].fx_up, &a);
        voice_fx_take_stats(s_line[line].fx_up8, &b);
        *out = b.samples >= a.samples ? b : a;
    }
    xSemaphoreGive(s_fx_mtx);
    out->fx = s_line[line].fx;
}

voice_fx_t audio_voice_fx(int line)
{
    return (line >= 0 && line < AUDIO_NUM_LINES) ? s_line[line].fx : VOICE_FX_NONE;
}

void audio_tx_external(int line, bool enable)
{
    if (enable) audio_wake();
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    portENTER_CRITICAL(&s_mux);
    s_line[line].src = enable ? SRC_EXTERNAL : SRC_SILENCE;
    portEXIT_CRITICAL(&s_mux);
}

void audio_set_tx_overlay(int line, audio_tx_overlay_fn fn, void *ctx)
{
    if (fn) audio_wake();
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    portENTER_CRITICAL(&s_mux);
    s_line[line].overlay = fn;
    s_line[line].overlay_ctx = fn ? ctx : NULL;
    portEXIT_CRITICAL(&s_mux);
}

void audio_set_uplink_inject(int line, bool on)
{
    if (on) audio_wake();
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    s_line[line].inject_uplink = on; /* read in audio_task's RX-processing loop; no lock needed for a single bool */
}

bool audio_uplink_inject_get(int line)
{
    return line >= 0 && line < AUDIO_NUM_LINES && s_line[line].inject_uplink;
}

uint32_t audio_ext_underruns(int line)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return 0;
    return s_line[line].ext_underruns;
}

int audio_ext_queued(int line)
{
    if (line < 0 || line >= AUDIO_NUM_LINES || !s_line[line].ext || s_line[line].inject_uplink) return -1;
    return (int)(xStreamBufferBytesAvailable(s_line[line].ext) / sizeof(int16_t));
}

size_t audio_ext_write(int line, const int16_t *mono, size_t n)
{
    if (line < 0 || line >= AUDIO_NUM_LINES || !s_line[line].ext) return 0;
    if (s_line[line].extwrite_tap) {
        s_line[line].extwrite_tap(line, mono, n, s_line[line].extwrite_ctx);
    }
    return xStreamBufferSend(s_line[line].ext, mono, n * sizeof(int16_t), 0)
           / sizeof(int16_t);
}

size_t audio_ext_write_downlink(int line, const int16_t *mono, size_t n)
{
    if (line < 0 || line >= AUDIO_NUM_LINES || !s_line[line].ext) return 0;
    if (s_line[line].inject_uplink) {
        /* Answering machine on a VoIP call: the greeting/beep are being
         * queued by the player, and this is the CALLER'S voice. Queuing it
         * too would interleave the two in one buffer (the caller hears the
         * greeting chopped up and their own voice echoed back). The
         * recorder still gets it, through the tap. */
        if (s_line[line].extwrite_tap) s_line[line].extwrite_tap(line, mono, n, s_line[line].extwrite_ctx);
        return n;
    }
    return audio_ext_write(line, mono, n);
}

void audio_set_rx_tap(int line, audio_rx_tap_fn fn, void *ctx)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    portENTER_CRITICAL(&s_mux);
    s_line[line].rx_tap = fn;
    s_line[line].rx_ctx = ctx;
    portEXIT_CRITICAL(&s_mux);
}

void audio_add_diag_tap(int line, audio_rx_tap_fn fn, void *ctx)
{
    audio_wake();
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    portENTER_CRITICAL(&s_mux);
    s_line[line].diag_tap = fn;
    s_line[line].diag_ctx = ctx;
    portEXIT_CRITICAL(&s_mux);
}

void audio_remove_diag_tap(int line)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    portENTER_CRITICAL(&s_mux);
    s_line[line].diag_tap = NULL;
    s_line[line].diag_ctx = NULL;
    portEXIT_CRITICAL(&s_mux);
}

void audio_add_downlink_tap(int line, audio_rx_tap_fn fn, void *ctx)
{
    audio_wake();
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    portENTER_CRITICAL(&s_mux);
    s_line[line].downlink_tap = fn;
    s_line[line].downlink_ctx = ctx;
    portEXIT_CRITICAL(&s_mux);
}

void audio_remove_downlink_tap(int line)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    portENTER_CRITICAL(&s_mux);
    s_line[line].downlink_tap = NULL;
    s_line[line].downlink_ctx = NULL;
    portEXIT_CRITICAL(&s_mux);
}

void audio_add_extwrite_tap(int line, audio_rx_tap_fn fn, void *ctx)
{
    audio_wake();
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    portENTER_CRITICAL(&s_mux);
    s_line[line].extwrite_tap = fn;
    s_line[line].extwrite_ctx = ctx;
    portEXIT_CRITICAL(&s_mux);
}

void audio_remove_extwrite_tap(int line)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    portENTER_CRITICAL(&s_mux);
    s_line[line].extwrite_tap = NULL;
    s_line[line].extwrite_ctx = NULL;
    portEXIT_CRITICAL(&s_mux);
}

/* record_tap-style plumbing, private to audio_echo_probe() -- deliberately
 * not reusing audio_rx_read()'s stream buffer (see its own doc comment: one
 * reader max, and the RTP task may already own it) or bringup.c's identical
 * helper for `record` (that one streams to storage in chunks; this one just
 * needs a single bounded in-RAM capture). */
typedef struct {
    StreamBufferHandle_t sb;
} echo_probe_tap_ctx_t;

static void echo_probe_tap(int line, const int16_t *mono, size_t n, void *ctx)
{
    (void)line;
    echo_probe_tap_ctx_t *c = ctx;
    xStreamBufferSend(c->sb, mono, n * sizeof(int16_t), 0);
}

/* Background noise is measured for 1.5 s in 100 ms blocks before the burst,
 * and the result is trusted only if the blocks agree: a floor measured over a
 * moment that happened to be quiet (or loud) would make a real echo vanish
 * or a cough look like one.
 *
 * Memory: the samples are processed as they arrive (a 10 KB stream buffer and
 * a 1 KB chunk) rather than stored, because a board with a microSD card
 * fitted can have no free block bigger than about 24 KB. The echo itself is
 * reduced to the loudest sample of each millisecond; the console's envelope
 * plot gets the raw samples only if it passed a buffer for them. */
#define ECHO_NOISE_BLOCKS    15
#define ECHO_NOISE_BLOCK_MS  100
#define ECHO_CHUNK           480        /* samples handled at a time (10 ms at 48 kHz) */
#define ECHO_MAX_LISTEN_MS   1000       /* the envelope holds 1 ms per entry */

bool audio_echo_probe(int line, uint32_t burst_hz, uint32_t burst_ms,
                       uint32_t listen_ms, int16_t *cap_out, size_t cap_out_n,
                       audio_echo_probe_t *out)
{
    if (line < 0 || line >= AUDIO_NUM_LINES || !out) return false;
    memset(out, 0, sizeof(*out));
    if (listen_ms > ECHO_MAX_LISTEN_MS) listen_ms = ECHO_MAX_LISTEN_MS;

    uint32_t sr = s_sr;
    size_t n_samples = (size_t)((uint64_t)sr * listen_ms / 1000);
    size_t blk = (size_t)((uint64_t)sr * ECHO_NOISE_BLOCK_MS / 1000);
    size_t ms1 = sr / 1000;                       /* samples per millisecond */
    int16_t *chunk = malloc(ECHO_CHUNK * sizeof(int16_t));
    uint16_t *env = calloc(ECHO_MAX_LISTEN_MS, sizeof(uint16_t));
    /* Slack for the time the caller spends processing between receives; the tap
     * never blocks, so an undersized buffer silently drops samples. */
    StreamBufferHandle_t sb = xStreamBufferCreate(4 * ECHO_CHUNK * sizeof(int16_t) * 2, 1);
    if (!chunk || !env || !sb) {
        ESP_LOGW(TAG, "echo probe: not enough free memory to run (largest free block %u bytes)",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        free(chunk); free(env);
        if (sb) vStreamBufferDelete(sb);
        return false;
    }
    echo_probe_tap_ctx_t ctx = { .sb = sb };

    /* 1. Quiet the line (a dial tone would otherwise be in the measurement),
     *    let what was playing drain out of the DMA buffers, then listen. */
    audio_tx_silence(line);
    vTaskDelay(pdMS_TO_TICKS(200));
    audio_add_diag_tap(line, echo_probe_tap, &ctx);
    uint64_t sum = 0;
    uint32_t bmax = 0;
    bool ok = true;
    for (int bi = 0; bi < ECHO_NOISE_BLOCKS && ok; bi++) {
        uint64_t acc = 0;
        size_t done = 0;
        while (done < blk) {
            size_t want = blk - done < ECHO_CHUNK ? blk - done : ECHO_CHUNK;
            size_t n = xStreamBufferReceive(sb, chunk, want * sizeof(int16_t), pdMS_TO_TICKS(500)) / sizeof(int16_t);
            if (n == 0) { ok = false; break; }
            for (size_t i = 0; i < n; i++) acc += (uint64_t)((int32_t)chunk[i] * chunk[i]);
            done += n;
        }
        if (!ok) break;
        uint32_t r = (uint32_t)sqrt((double)acc / (double)blk);
        sum += r;
        if (r > bmax) bmax = r;
    }
    audio_remove_diag_tap(line);
    if (!ok) {
        ESP_LOGW(TAG, "echo probe: no audio arrived while measuring the background");
        vStreamBufferDelete(sb); free(chunk); free(env);
        return false;
    }
    uint32_t noise_rms = (uint32_t)(sum / ECHO_NOISE_BLOCKS);
    out->noise_rms = noise_rms;
    out->noise_max_rms = bmax;
    /* Steady: no block louder than half as much again as the average (plus a
     * little slack for a very quiet floor). */
    out->noise_steady = bmax <= noise_rms + noise_rms / 2 + 4;
    xStreamBufferReset(sb);

    /* 2. The burst. Tap first, THEN emit: starting the burst before the tap is
     *    armed would lose the very leading edge this measurement is all about. */
    audio_add_diag_tap(line, echo_probe_tap, &ctx);
    audio_tx_burst(line, (float)burst_hz, 0.0f, 0.8f, burst_ms);

    size_t got = 0;
    int32_t peak = 0;
    size_t peak_i = 0;
    while (got < n_samples) {
        size_t want = n_samples - got < ECHO_CHUNK ? n_samples - got : ECHO_CHUNK;
        size_t n = xStreamBufferReceive(sb, chunk, want * sizeof(int16_t), pdMS_TO_TICKS(500)) / sizeof(int16_t);
        if (n == 0) break;
        for (size_t i = 0; i < n; i++) {
            size_t gi = got + i;
            int32_t a = chunk[i] < 0 ? -chunk[i] : chunk[i];
            if (a > peak) { peak = a; peak_i = gi; }
            size_t m = gi / ms1;
            if (m < ECHO_MAX_LISTEN_MS && a > env[m]) env[m] = (uint16_t)(a > 65535 ? 65535 : a);
            if (cap_out && gi < cap_out_n) cap_out[gi] = chunk[i];
        }
        got += n;
    }
    audio_remove_diag_tap(line);
    vStreamBufferDelete(sb);
    audio_tx_silence(line);
    free(chunk);

    if (got == 0) { free(env); return false; }
    if (cap_out && cap_out_n > got) memset(cap_out + got, 0, (cap_out_n - got) * sizeof(int16_t));

    /* A floor of 0 or 1 would call anything an echo. */
    uint32_t floor_rms = noise_rms < 2 ? 2 : noise_rms;

    /* Tail: the last millisecond still above max(4x noise floor, 5% of peak),
     * scanned from the end so a mid-burst dip doesn't cut it short. */
    int32_t thresh = (int32_t)floor_rms * 4;
    if (thresh < peak / 20) thresh = peak / 20;
    size_t peak_m = peak_i / ms1, last_m = got / ms1;
    if (last_m > ECHO_MAX_LISTEN_MS) last_m = ECHO_MAX_LISTEN_MS;
    size_t tail_i = peak_i;
    for (size_t m = last_m; m > peak_m; m--) {
        if (env[m - 1] > thresh) { tail_i = m * ms1 - 1; break; }
    }
    free(env);

    out->leak_detected = peak >= (int32_t)floor_rms * 4;
    out->peak = peak;
    out->delay_ms = (double)peak_i * 1000.0 / (double)sr;
    out->tail_ms = tail_i > peak_i ? (double)(tail_i - peak_i) * 1000.0 / (double)sr : 0.0;
    return true;
}

size_t audio_rx_read(int line, int16_t *mono, size_t n, uint32_t timeout_ms)
{
    audio_wake();
    if (line < 0 || line >= AUDIO_NUM_LINES || !s_line[line].rx) return 0;
    s_line[line].uplink_read_us = esp_timer_get_time();
    size_t got = xStreamBufferReceive(s_line[line].rx, mono, n * sizeof(int16_t),
                                      pdMS_TO_TICKS(timeout_ms)) / sizeof(int16_t);
    s_line[line].uplink_read_us = esp_timer_get_time();
    return got;
}

size_t audio_aec_read(int line, int16_t *mono, size_t n, uint32_t timeout_ms)
{
    if (line < 0 || line >= AUDIO_NUM_LINES || !s_line[line].aec_out) return 0;
    s_line[line].uplink_read_us = s_line[line].aec_read_us = esp_timer_get_time();
    size_t got = xStreamBufferReceive(s_line[line].aec_out, mono, n * sizeof(int16_t),
                                      pdMS_TO_TICKS(timeout_ms)) / sizeof(int16_t);
    s_line[line].uplink_read_us = s_line[line].aec_read_us = esp_timer_get_time();
    return got;
}

uint16_t audio_tx_level(int line)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return 0;
    return s_line[line].tx_level;
}

uint16_t audio_rx_level(int line)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return 0;
    return s_line[line].rx_level;
}

void audio_set_test_loopback(bool on)
{
    if (on) audio_wake();
    s_test_loopback = on;
}

bool audio_test_loopback(void)
{
    return s_test_loopback;
}

/* Fill one line's mono TX frame according to its current source. */
static void fill_tx_line(int line, int16_t *out, size_t n)
{
    /* Copy out the volatile bits under lock, then synthesize outside it. */
    line_t snap;
    portENTER_CRITICAL(&s_mux);
    snap = s_line[line];
    portEXIT_CRITICAL(&s_mux);

    switch (snap.src) {
        case SRC_TONE: {
            progress_tone_fill(&snap.prog, out, n);
            portENTER_CRITICAL(&s_mux);
            if (s_line[line].src == SRC_TONE) s_line[line].prog = snap.prog;
            portEXIT_CRITICAL(&s_mux);
            break;
        }
        case SRC_DTMF: {
            size_t emit = (snap.dtmf_left < n) ? snap.dtmf_left : n;
            if (emit) tone_osc_fill(&snap.dtmf, out, emit);
            for (size_t i = emit; i < n; i++) out[i] = 0;
            portENTER_CRITICAL(&s_mux);
            if (s_line[line].src == SRC_DTMF) {
                s_line[line].dtmf = snap.dtmf;
                s_line[line].dtmf_left = (snap.dtmf_left > emit) ? snap.dtmf_left - emit : 0;
                if (s_line[line].dtmf_left == 0) s_line[line].src = SRC_SILENCE;
            }
            portEXIT_CRITICAL(&s_mux);
            break;
        }
        case SRC_BRIDGE: {
            int from = snap.bridge_from;
            if (from >= 0 && from < AUDIO_NUM_LINES && s_rx_mono[from]) {
                memcpy(out, s_rx_mono[from], n * sizeof(int16_t));
                fx_at_8k(snap.fx_down, snap.fx, out, n, &s_line[line].fx_down_prev, s_sr);
            } else {
                memset(out, 0, n * sizeof(int16_t));
            }
            break;
        }
        case SRC_EXTERNAL: {
            size_t got = 0;
            if (snap.ext) {
                got = xStreamBufferReceive(snap.ext, out, n * sizeof(int16_t), 0)
                      / sizeof(int16_t);
            }
            if (got < n) s_line[line].ext_underruns++;
            for (size_t i = got; i < n; i++) out[i] = 0; /* underrun -> silence */
            fx_at_8k(snap.fx_down, snap.fx, out, n, &s_line[line].fx_down_prev, s_sr);
            break;
        }
        case SRC_SILENCE:
        default:
            memset(out, 0, n * sizeof(int16_t));
            break;
    }
    if (snap.overlay) snap.overlay(line, out, n, snap.overlay_ctx);
}

static uint16_t rms_of(const int16_t *x, size_t n)
{
    if (!n) return 0;
    uint64_t acc = 0;
    for (size_t i = 0; i < n; i++) acc += (int32_t)x[i] * x[i];
    return (uint16_t)sqrt((double)acc / (double)n);
}

/* Something still needs the pipeline running, independent of what the layer
 * above says. The telephony DTMF rx_tap is deliberately NOT counted -- it's
 * registered permanently on every line, and DTMF only matters off-hook,
 * which the layer above already reports as not-idle. */
static bool audio_busy(void)
{
    if (s_test_loopback) return true;
    for (int i = 0; i < AUDIO_NUM_LINES; i++) {
        const line_t *l = &s_line[i];
        if (l->src != SRC_SILENCE || l->overlay || l->inject_uplink || l->diag_tap ||
            l->downlink_tap || l->extwrite_tap) {
            return true;
        }
    }
    return (esp_timer_get_time() - s_last_use_us) < (int64_t)AUDIO_PAUSE_AFTER_MS * 1000;
}

void audio_allow_pause(bool allow)
{
    if (!allow) s_last_use_us = esp_timer_get_time();
    s_allow_pause = allow;
    if (!allow && s_paused && s_task) xTaskNotifyGive(s_task);
}

bool audio_is_paused(void) { return s_paused; }

/* audio_task side: hand one decimated block to aec_task. Never blocks; if
 * the canceller has fallen 30 ms behind, this block goes up uncancelled
 * rather than late (counted in s_aec_drops). */
static void aec_submit(int line, const int16_t *ref8, const int16_t *near8, size_t m)
{
    static aec_job_t job;   /* audio_task only; too big for its stack twice over */
    job.line = (uint8_t)line;
    job.inject = s_line[line].inject_uplink;
    job.m = (uint16_t)m;
    memcpy(job.ref, ref8, m * sizeof(int16_t));
    memcpy(job.near, near8, m * sizeof(int16_t));
    if (aec_task_start() && xQueueSend(s_aec_q, &job, 0) == pdTRUE) return;
    s_aec_drops++;
    xStreamBufferSend(s_line[line].aec_out, near8, m * sizeof(int16_t), 0);
}

/* Below audio_io, so a slow canceller block can never delay playback. */
static void aec_task(void *arg)
{
    static aec_job_t job;
    while (1) {
        if (xQueueReceive(s_aec_q, &job, portMAX_DELAY) != pdTRUE) continue;
        int line = job.line;
        /* While the answering machine injects its own TX as the uplink,
         * "mic" and "speaker" are the same signal: the canceller would
         * subtract the greeting from itself and the caller would hear it
         * chopped and ~25 dB down. */
        if (!job.inject)
            aec_process(line, job.ref, job.near, job.near, job.m); /* in-place */
        if (esp_timer_get_time() - s_line[line].uplink_read_us < 500000 &&
            s_line[line].fx != VOICE_FX_NONE) {
            /* fx_release_pending() frees fx_up8 under this mutex on audio_task. */
            xSemaphoreTake(s_fx_mtx, portMAX_DELAY);
            voice_fx_process(s_line[line].fx_up8, s_line[line].fx, job.near, job.m);
            xSemaphoreGive(s_fx_mtx);
        }
        xStreamBufferSend(s_line[line].aec_out, job.near, job.m * sizeof(int16_t), 0);
    }
}

void audio_timing(audio_timing_t *out)
{
    /* One DMA buffer is AUDIO_DMA_FRAMES samples; one canceller block 10 ms. */
    out->earpiece_lost_ms = (uint32_t)((uint64_t)s_tx_underflows * AUDIO_DMA_FRAMES * 1000 / s_sr);
    out->mic_lost_ms      = (uint32_t)((uint64_t)s_rx_overflows * AUDIO_DMA_FRAMES * 1000 / s_sr);
    out->uncancelled_ms   = s_aec_drops * 10;
    out->work_max_us   = s_work_max_us;
    s_work_max_us = 0;
    out->aec_stack_free = s_aec_task ? (uint32_t)uxTaskGetStackHighWaterMark(s_aec_task) : 0;
}

static volatile uint32_t s_heartbeat;
uint32_t audio_heartbeat(void) { return s_heartbeat; }

static void audio_task(void *arg)
{
    const size_t n = s_frame;
    int16_t *txL = malloc(n * sizeof(int16_t));
    int16_t *txR = malloc(n * sizeof(int16_t));
    int16_t *interleaved = malloc(n * 2 * sizeof(int16_t));
    if (!txL || !txR || !interleaved) {
        ESP_LOGE(TAG, "frame buffer alloc failed");
        vTaskDelete(NULL);
        return;
    }

    while (1) {
        s_heartbeat++;
        fx_release_pending();
        bool want_pause = s_allow_pause && !audio_busy();
        if (!s_paused && want_pause) {
            i2s_channel_disable(s_tx);
            i2s_channel_disable(s_rx);
            s_paused = true;
            ESP_LOGI(TAG, "all lines idle -- audio pipeline paused");
        }
        if (s_paused) {
            if (want_pause) {
                /* Woken early by audio_wake()/audio_allow_pause(false); the
                 * timeout just re-checks in case a flag changed silently. */
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
                continue;
            }
            int64_t t0 = esp_timer_get_time();
            /* The ring plays out before the first write lands: not a miss. */
            s_tx_primed = false;
            i2s_channel_enable(s_tx);
            i2s_channel_enable(s_rx);
            s_paused = false;
            ESP_LOGI(TAG, "audio pipeline resumed (%lld us)",
                     (long long)(esp_timer_get_time() - t0));
        }

        /* Always drain the codec RX so the I2S channel can't back up, even
         * when we're going to substitute the loopback source below. */
        size_t bytes_read = 0, got = 0;
        if (i2s_channel_read(s_rx, interleaved, n * 2 * sizeof(int16_t),
                             &bytes_read, pdMS_TO_TICKS(100)) == ESP_OK) {
            got = bytes_read / (2 * sizeof(int16_t));
        }
        int64_t t_work = esp_timer_get_time();   /* from here to the TX write: this frame's work */
        if (got) {
            for (int line = 0; line < AUDIO_NUM_LINES; line++) {
                for (size_t i = 0; i < got; i++) {
                    s_rx_mono[line][i] = interleaved[2 * i + line];
                }
            }
        }

        /* Build TX. */
        fill_tx_line(0, txL, n);
        fill_tx_line(1, txR, n);
        s_line[0].tx_level = rms_of(txL, n);
        s_line[1].tx_level = rms_of(txR, n);

        /* Downlink tap: observes exactly what's about to be played on this
         * line -- for a call, the decoded network audio, before it ever
         * reaches the DAC/earpiece. Independent of test_loopback (which
         * only affects the uplink/RX-processing side below) and of the
         * uplink-side rx_tap/diag_tap (which observe the mic/uplink signal,
         * the opposite direction) -- see audio_add_downlink_tap()'s comment
         * in audio.h for what this is for. */
        if (s_line[0].downlink_tap) s_line[0].downlink_tap(0, txL, n, s_line[0].downlink_ctx);
        if (s_line[1].downlink_tap) s_line[1].downlink_tap(1, txR, n, s_line[1].downlink_ctx);

        /* RX processing: real ADC input, or (test loopback) the TX we just
         * built, so a played tone/DTMF/clip is level-metered, DTMF-detected
         * and readable back without a handset. */
        for (int line = 0; line < AUDIO_NUM_LINES; line++) {
            /* Per-line uplink injection (audio_set_uplink_inject(), for the
             * answering machine's auto-answer path) does the exact same
             * TX-becomes-RX swap as the global test_loopback below, just
             * scoped to one line -- either one substitutes this line's own
             * current TX output for its mic input on the uplink side. */
            bool loop = s_test_loopback || s_line[line].inject_uplink;
            size_t rxn = loop ? n : got;
            const int16_t *src = loop ? (line == 0 ? txL : txR) : s_rx_mono[line];
            s_line[line].rx_level = rms_of(src, rxn);
            if (rxn && s_line[line].rx_tap) {
                s_line[line].rx_tap(line, src, rxn, s_line[line].rx_ctx);
            }
            if (rxn && s_line[line].diag_tap) {
                s_line[line].diag_tap(line, src, rxn, s_line[line].diag_ctx);
            }
            if (rxn && s_line[line].rx) {
                /* Taps above keep the raw mic (DTMF detection must still
                 * hear the '0' that turns an effect off); only the uplink
                 * VoIP reads gets the effect. */
                const int16_t *up = src;
                /* Not while a call takes the echo-cancelled stream instead:
                 * that one gets the effect below, and nobody reads this one. */
                int64_t now = esp_timer_get_time();
                bool wanted = now - s_line[line].uplink_read_us < 500000 &&
                              now - s_line[line].aec_read_us >= 500000;
                if (wanted && s_line[line].fx != VOICE_FX_NONE && s_line[line].fx_up && s_fx_tmp[line]) {
                    memcpy(s_fx_tmp[line], src, rxn * sizeof(int16_t));
                    fx_at_8k(s_line[line].fx_up, s_line[line].fx, s_fx_tmp[line], rxn,
                             &s_line[line].fx_up_prev, s_sr);
                    up = s_fx_tmp[line];
                }
                xStreamBufferSend(s_line[line].rx, up, rxn * sizeof(int16_t), 0);
            }
            /* Echo cancellation. Both signals are taken from HERE on purpose:
             * `tx` is the frame about to be handed to I2S (what will actually
             * be played), and `src` is the frame the mic just captured -- same
             * task, same iteration, so the offset between them is the fixed
             * hardware pipeline delay that aec_set_delay_ms() compensates.
             * Taking the reference from where RTP arrives instead would add
             * the variable playout-buffer depth and no fixed delay could
             * align it. Decimated 6:1 to the canceller's 8 kHz (see aec.h for
             * why it doesn't run at 48 kHz). */
            /* Only while a call is reading the result: off-hook on dial tone
             * there's nothing to send, and a loud steady reference would keep
             * the filter adapting flat out for nothing. The filtering itself
             * runs on aec_task (see aec_submit()). */
            bool aec_run = rxn && s_line[line].aec_out && aec_is_enabled(line) &&
                           esp_timer_get_time() - s_line[line].aec_read_us < 500000;
            aec_set_in_use(line, aec_run);
            if (aec_run) {
                const int16_t *tx = (line == 0) ? txL : txR;
                int16_t ref8[AUDIO_AEC_BLOCK], near8[AUDIO_AEC_BLOCK];
                size_t m = 0;
                for (size_t i = 0; i < rxn && m < AUDIO_AEC_BLOCK; i++) {
                    s_line[line].dec_ref_acc  += tx[i];
                    s_line[line].dec_near_acc += src[i];
                    if (++s_line[line].dec_n == 6) {
                        ref8[m]  = (int16_t)(s_line[line].dec_ref_acc / 6);
                        near8[m] = (int16_t)(s_line[line].dec_near_acc / 6);
                        m++;
                        s_line[line].dec_ref_acc = s_line[line].dec_near_acc = 0;
                        s_line[line].dec_n = 0;
                    }
                }
                if (m) aec_submit(line, ref8, near8, m);
            }
        }

        /* Write TX. */
        for (size_t i = 0; i < n; i++) {
            interleaved[2 * i + 0] = txL[i];
            interleaved[2 * i + 1] = txR[i];
        }
        uint32_t work_us = (uint32_t)(esp_timer_get_time() - t_work);
        if (work_us > s_work_max_us) s_work_max_us = work_us;
        size_t written = 0;
        i2s_channel_write(s_tx, interleaved, n * 2 * sizeof(int16_t),
                          &written, pdMS_TO_TICKS(100));
        s_tx_primed = true;
    }
}

esp_err_t audio_init(const audio_config_t *cfg)
{
    audio_config_t c = cfg ? *cfg : AUDIO_DEFAULT_CONFIG();
    if (c.sample_rate == 0) c.sample_rate = 48000;
    s_sr = c.sample_rate;
    s_frame = c.frame_samples ? c.frame_samples : (s_sr / 100);
    int nbuf = (c.num_lines > 0 && c.num_lines < AUDIO_NUM_LINES) ? c.num_lines : AUDIO_NUM_LINES;
    if (!s_fx_mtx) s_fx_mtx = xSemaphoreCreateMutexStatic(&s_fx_mtx_buf);

    for (int i = 0; i < AUDIO_NUM_LINES; i++) {
        memset(&s_line[i], 0, sizeof(s_line[i]));
        s_line[i].src = SRC_SILENCE;
        s_line[i].bridge_from = -1;
        s_rx_mono[i]  = calloc(s_frame, sizeof(int16_t));
        s_fx_tmp[i]   = calloc(s_frame, sizeof(int16_t));
        if (!s_rx_mono[i]) {
            ESP_LOGE(TAG, "line %d buffer alloc failed", i);
            return ESP_ERR_NO_MEM;
        }
        /* A line the board doesn't have gets no stream buffers: every reader
         * and writer below already treats a NULL one as "nothing there". */
        if (i >= nbuf) continue;
        s_line[i].ext = xStreamBufferCreate(s_frame * 8 * sizeof(int16_t), 1);
        s_line[i].rx  = xStreamBufferCreate(s_frame * 8 * sizeof(int16_t), 1);
        /* 8 kHz, so an eighth the byte count of `rx` for the same time span. */
        s_line[i].aec_out = xStreamBufferCreate(AUDIO_AEC_BLOCK * 8 * sizeof(int16_t), 1);
        if (!s_line[i].ext || !s_line[i].rx || !s_line[i].aec_out) {
            ESP_LOGE(TAG, "line %d buffer alloc failed", i);
            return ESP_ERR_NO_MEM;
        }
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    /* Default (dma_desc_num=6, dma_frame_num=240) is 1440 frames = 30ms of
     * DMA ring per direction at 48kHz -- up to ~60ms round-trip just from
     * this, which is most of the 12-52ms local echo-path delay the AEC has
     * to cover (the ES8388 codec itself adds negligible delay; this ring is
     * the real "buffering" for a digital I2S link). Halved here: 4x180 =
     * 720 frames = 15ms/direction. Still >= 2 descriptors' worth of slack
     * ahead of audio_task's own 10ms (s_frame) processing block, so a
     * single late wakeup doesn't starve the ring -- but less slack than
     * before, so a *sustained* stall (WiFi/SD/etc. blocking audio_task for
     * multiple frames) is more likely to produce an audible glitch than it
     * was. Tune via aec sweep; revert to the default pair above if this
     * causes audible clicks in normal use. It did, with the echo canceller
     * running inside audio_task (pops every few seconds on VoIP calls): the
     * canceller moved to its own task rather than growing this ring, which
     * would have moved the echo ~15 ms and invalidated every board's saved
     * AEC delay. audio_timing() counts any starvation that's left. */
    chan_cfg.dma_desc_num = 4;
    chan_cfg.dma_frame_num = AUDIO_DMA_FRAMES;
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, &s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err));
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(s_sr),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_I2S_MCLK,
            .bclk = BOARD_I2S_BCLK,
            .ws   = BOARD_I2S_LRCK,
            .dout = BOARD_I2S_DOUT,
            .din  = BOARD_I2S_DIN,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    /* MCLK = 256 * fs (= 12.288 MHz at 48 kHz). */
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

    if ((err = i2s_channel_init_std_mode(s_tx, &std_cfg)) != ESP_OK ||
        (err = i2s_channel_init_std_mode(s_rx, &std_cfg)) != ESP_OK) {
        ESP_LOGE(TAG, "i2s init std: %s", esp_err_to_name(err));
        return err;
    }
    const i2s_event_callbacks_t tx_cbs = { .on_send_q_ovf = on_tx_q_ovf };
    const i2s_event_callbacks_t rx_cbs = { .on_recv_q_ovf = on_rx_q_ovf };
    if (i2s_channel_register_event_callback(s_tx, &tx_cbs, NULL) != ESP_OK ||
        i2s_channel_register_event_callback(s_rx, &rx_cbs, NULL) != ESP_OK)
        ESP_LOGW(TAG, "no I2S overflow callbacks: audio_timing() will read 0");
    i2s_channel_enable(s_tx);
    i2s_channel_enable(s_rx);

    BaseType_t ok = xTaskCreate(audio_task, "audio_io", 4096, NULL,
                                configMAX_PRIORITIES - 3, &s_task);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "audio task create failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "audio up: %u Hz, frame=%u samples (%.1f ms), MCLK=256fs",
             (unsigned)s_sr, (unsigned)s_frame, 1000.0f * s_frame / s_sr);
    return ESP_OK;
}
