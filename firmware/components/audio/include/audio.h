/*
 * audio.h — I2S engine + per-line audio routing for the ES8388.
 *
 * The codec runs as an I2S slave at a fixed rate (default 48 kHz, 16-bit,
 * stereo). LEFT channel = Line 0, RIGHT channel = Line 1.
 *
 * Each line has ONE transmit source at a time (what the caller hears) and a
 * receive tap (what the caller says). Sources:
 *   - silence
 *   - a call-progress tone (dial/ringback/busy...)
 *   - a DTMF digit burst
 *   - a bridge from the other line (local inter-line call)
 *   - an external PCM stream (VoIP / file playback) via a stream buffer
 *
 * VoIP seam:
 *   audio_ext_write(line, ...)   feed downlink PCM (engine rate) toward phone
 *   audio_rx_read(line, ...)     pull uplink PCM (engine rate) from phone mic
 * Resampling to 8 kHz for G.711 is done in the `voip` component.
 */
#pragma once

#include "esp_err.h"
#include "tones.h"
#include "voice_fx.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_NUM_LINES 2

typedef struct {
    uint32_t sample_rate;   /* default/recommended 48000 (keeps codec MCLK=12.288MHz) */
    size_t   frame_samples; /* per-channel samples per I2S transfer; 0 => sample_rate/100 */
    int      num_lines;     /* lines that get call/playback buffers (~16 KB each); 0 => AUDIO_NUM_LINES */
} audio_config_t;

#define AUDIO_DEFAULT_CONFIG() (audio_config_t){ .sample_rate = 48000, .frame_samples = 0 }

/* Optional per-line receive tap, called from the audio task with mono PCM. */
typedef void (*audio_rx_tap_fn)(int line, const int16_t *mono, size_t n, void *ctx);

esp_err_t audio_init(const audio_config_t *cfg);
uint32_t  audio_sample_rate(void);

/* ---- transmit source selection (mutually exclusive per line) ---- */
void audio_tx_silence(int line);
void audio_tx_tone(int line, call_progress_t tone);
void audio_tx_dtmf(int line, char key, uint32_t ms);     /* one digit burst then silence */
/* Arbitrary dual-tone burst (f2=0 for single tone), then silence. Bring-up/test. */
void audio_tx_burst(int line, float f1, float f2, float amp, uint32_t ms);
void audio_tx_bridge(int line, int from_line, bool enable); /* hear `from_line` */
void audio_tx_external(int line, bool enable);           /* play from audio_ext_write() */

/* An overlay adds to whatever the line is sending (silence, a tone, the player's clip): the engine calls
 * fn(line, buf, n, ctx) once per frame, from the audio task, with the frame about to be played (mono, engine
 * rate, n samples). It must be quick and must not block or allocate. fn NULL removes it. After removing one,
 * wait a frame or two (20 ms) before freeing its ctx: the engine may still be inside the last call. The speaking
 * clock (timeclock.h) uses it for its ticks and tones, which have to land on wall-clock seconds. */
typedef void (*audio_tx_overlay_fn)(int line, int16_t *buf, size_t n, void *ctx);
void audio_set_tx_overlay(int line, audio_tx_overlay_fn fn, void *ctx);

/* Voice effect for a line in a call: changes what its earpiece hears from the
 * bridge/VoIP peer and what its uplink sends to VoIP. For a local call set it
 * on both lines (each shapes the other's voice). VOICE_FX_NONE turns it off. */
/* Plays a 350+450 Hz test burst on `line` and analyzes it for clipping and
 * distortion. digital=false measures what the SLIC returns on its Vout (the
 * analog path: DAC, SLIC input, SLIC output, ADC); digital=true measures the
 * samples just before the codec, to tell firmware problems from analog ones.
 * Blocks ~1.5 s plus ~0.3 s of analysis, so call it from a task other than the
 * audio or httpd worker. ESP_ERR_NOT_FOUND = no tone came back (result is
 * still filled in). */
typedef struct {
    float peak_dbfs;
    float tone_dbfs;                 /* average level of the two tones */
    float tone_a_dbfs, tone_b_dbfs;  /* 350 Hz, 450 Hz */
    float distortion_pct;            /* listed products vs. the tones */
    uint32_t clipped;                /* samples at full scale */
    float top_hz[3], top_dbfs[3];    /* strongest distortion products */
} tone_purity_t;
esp_err_t audio_tone_purity(int line, bool digital, tone_purity_t *out);
/* Measures the line's noise floor with no tone playing (~0.8 s); later analog
 * audio_tone_purity() calls on that line subtract it. Clear when done. */
esp_err_t audio_tone_purity_baseline(int line);
void audio_tone_purity_baseline_clear(int line);

/* Deterministic voice-effect measurement (fx_test.c): a pure tone through an
 * effect, then the strongest two spectral lines out. */
typedef struct {
    float peak_hz, peak_dbfs;        /* strongest line */
    float second_hz, second_dbfs;    /* strongest line >= 40 Hz away from it */
    float rms_dbfs, sample_peak_dbfs;
    float other_pct;                 /* energy outside those two lines */
    float env_ratio;                 /* quietest / loudest 10 ms block (tremolo ~0.3) */
    uint32_t clipped, limited;
    float us_avg, us_max;            /* software run: time to process one frame */
    uint32_t frame_us;               /* ... against the frame it must fit in */
} fx_tone_result_t;
/* In software only: tone -> effect -> measure. */
esp_err_t audio_fx_tone_test(voice_fx_t fx, float hz, float amp, fx_tone_result_t *out);
/* Through the engine's effect path, the DAC, the SLIC and back in through the
 * hybrid and ADC. The line must be idle (on-hook). */
esp_err_t audio_fx_roundtrip(int line, voice_fx_t fx, float hz, float amp, fx_tone_result_t *out);

esp_err_t  audio_set_voice_fx(int line, voice_fx_t fx);
voice_fx_t audio_voice_fx(int line);
/* Levels through the effect on `line` since the last call (downlink = what its
 * earpiece hears, otherwise the uplink VoIP reads). Resets the window. */
void audio_voice_fx_stats(int line, bool downlink, voice_fx_stats_t *out);

/* Substitutes this line's own current TX output (tone/player/external --
 * whatever audio_tx_*() last selected) for its mic input on the uplink side
 * (rx_tap/diag_tap, audio_rx_read(), and the AEC "near" signal) -- same
 * TX-becomes-RX swap audio_set_test_loopback() already does for bring-up,
 * scoped to one line instead of both, and meant for production use: the
 * answering machine's auto-answer path (telephony.c) turns this on so a
 * VoIP caller actually hears the greeting/beep (normally the RTP tx task
 * reads real mic input, which is just room silence with no one physically
 * holding the handset) and the greeting/beep tones reach them the same way
 * a real answer would send mic audio. Off by default; turn back off when
 * a real human takes the line over (see telephony.c's barge-in handling) --
 * their real mic needs to reach the far end again, not this line's own TX. */
void audio_set_uplink_inject(int line, bool on);
bool audio_uplink_inject_get(int line);

/* ---- external PCM (VoIP / file) ---- */
/* Push engine-rate mono PCM to a line's external buffer. Returns bytes queued. */
size_t audio_ext_write(int line, const int16_t *mono, size_t n);
/* Like audio_ext_write(), for the far end's decoded voice (rtp.c). Identical
 * except while the answering machine is answering a VoIP call
 * (audio_set_uplink_inject()): then the audio only reaches the extwrite tap
 * (the recorder) and is not queued, so it can't interleave with the
 * greeting the player is queueing into the same buffer. */
size_t audio_ext_write_downlink(int line, const int16_t *mono, size_t n);
/* How many 10 ms frames, since boot, the engine played silence in place of
 * external audio because the source (player, VoIP) was late. A clip ending
 * adds one; a dropout adds several. */
uint32_t audio_ext_underruns(int line);
/* Samples (engine rate) queued in a line's external buffer, waiting to
 * play; -1 while audio_ext_write_downlink() isn't queueing (see above), so
 * the level says nothing about the downlink. rtp.c keeps its playout in
 * step with the engine by it. */
int audio_ext_queued(int line);

/* Whether the audio engine is keeping up: milliseconds of audio since boot
 * (both lines share one I2S link). Any of the first three going up during
 * a call is an audible pop or a dropout:
 *  earpiece_lost_ms  the engine wrote too late, so the codec replayed old
 *                    audio to the earpieces (counted in 3.75 ms DMA buffers)
 *  mic_lost_ms       the engine read too late, so mic audio was dropped
 *                    (same unit)
 *  uncancelled_ms    the echo canceller fell 30 ms behind and the uplink
 *                    went out without it (10 ms blocks)
 *  work_max_us       the longest one frame's processing took (out of 10 000)
 *                    since the last call to this function, which resets it */
typedef struct {
    uint32_t earpiece_lost_ms, mic_lost_ms, uncancelled_ms, work_max_us;
    uint32_t aec_stack_free;    /* echo canceller task's unused stack at its
                                 * deepest so far, bytes; 0 = not started */
} audio_timing_t;
void audio_timing(audio_timing_t *out);

/* Counts the audio engine's loops (every 10 ms; twice a second while paused):
 * the watchdog restarts the board if it stops moving. 0 until it has started. */
uint32_t audio_heartbeat(void);

/* ---- receive ---- */
void   audio_set_rx_tap(int line, audio_rx_tap_fn fn, void *ctx);
/* Pull engine-rate mono PCM captured from a line's mic (uplink). BACKED BY A
 * SINGLE-READER STREAM BUFFER: exactly one consumer may block on this per
 * line at a time (this is what the VoIP RTP tx task uses while a call is
 * up). Calling this concurrently from a second task (e.g. a console 'record'
 * command) on a line that's already mid-call WILL crash -- FreeRTOS asserts
 * on a second task blocking to receive on the same stream buffer. For a
 * diagnostic capture that needs to run *alongside* whatever's already
 * consuming this line (the whole point of most echo/audio debugging), use
 * audio_add_diag_tap() instead -- a synchronous callback, not a second
 * stream-buffer reader, so it can't collide with the RTP task. */
size_t audio_rx_read(int line, int16_t *mono, size_t n, uint32_t timeout_ms);

/* Second, independent RX tap slot reserved for diagnostics (console 'record',
 * echo debugging tools, etc.) -- separate from audio_set_rx_tap()'s slot,
 * which telephony.c owns permanently for DTMF detection. Coexists safely
 * with an active call: both taps and the rx stream buffer are fed from the
 * same synchronous point in the audio task, so a diag tap never competes
 * with the RTP task's audio_rx_read(). Callback runs on the audio task --
 * keep it fast, no blocking/malloc/logging. Only one diag tap per line;
 * audio_add_diag_tap() replaces whatever was previously registered. */
void audio_add_diag_tap(int line, audio_rx_tap_fn fn, void *ctx);
void audio_remove_diag_tap(int line);

/* Downlink tap: observes what's about to be PLAYED on a line -- the
 * opposite direction from rx_tap/diag_tap above (both of which see the
 * mic/uplink signal). For an active call this is the decoded network
 * audio, captured before it ever reaches the DAC/earpiece -- no acoustic
 * path, no echo, no room noise, so it's what actually shows whether a
 * dropout happened somewhere upstream (network/jitter/decode/DMA), as
 * opposed to the receiving handset's own analog path. Independent of
 * test_loopback (which only substitutes the uplink/RX-processing side) and
 * of the AEC path (which is derived from the uplink, not this). Same
 * fast/non-blocking constraints as the taps above -- runs on the audio
 * task. See bring-up's `record_downlink` console command. */
void audio_add_downlink_tap(int line, audio_rx_tap_fn fn, void *ctx);
void audio_remove_downlink_tap(int line);

/* Observes exactly what's written via audio_ext_write() for this line --
 * decoded VoIP downlink audio (rtp.c) or a locally played clip (player.c),
 * whichever is currently feeding it -- BEFORE it's muxed into this line's
 * selected TX source (see tx_src_t). Unlike audio_add_downlink_tap() above
 * (which observes the muxed TX *output*, so it only sees this content while
 * SRC_EXTERNAL happens to be the currently selected source), this fires
 * regardless of what audio_tx_*() has this line set to right now -- needed
 * by the answering machine (telephony.c/recorder.c) to keep capturing a
 * VoIP caller's voice through the actual recording phase, where the line's
 * own TX is silenced (so the caller doesn't hear a repeating beep) but
 * their audio must still be captured. Runs on whichever task calls
 * audio_ext_write() (rtp.c's rx task, or player's task), not necessarily
 * the audio task -- same fast/non-blocking constraints apply regardless. */
void audio_add_extwrite_tap(int line, audio_rx_tap_fn fn, void *ctx);
void audio_remove_extwrite_tap(int line);

/* Simple RMS level (0..32767) of the most recent RX frame for a line. */
uint16_t audio_rx_level(int line);

/* RMS level (0..32767) of the most recent TX frame for a line: what its
 * earpiece is being sent (dial tone, a clip, a call's far end). */
uint16_t audio_tx_level(int line);

/* ---- echo-cancelled uplink (8 kHz) ----
 * Only produced while the canceller is enabled for the line (see aec.h). The
 * engine already has both signals the canceller needs -- the frame about to
 * be played and the frame just captured -- aligned in one audio_task pass, so
 * cancellation happens there and the result is published here at 8 kHz, ready
 * for G.711 without the caller re-decimating.
 *
 * The 48 kHz audio_rx_read() path is deliberately left carrying the RAW mic
 * signal: recording and echoprobe have to keep measuring the hardware, not
 * the canceller's output. */
#define AUDIO_AEC_BLOCK 80 /* 10 ms at 8 kHz -- one engine frame decimated 6:1 */
size_t audio_aec_read(int line, int16_t *mono, size_t n, uint32_t timeout_ms);

/* Test-only digital loopback: feed the synthesized TX back into the RX
 * processing chain (level meter / DTMF detector / rx read) so automated
 * tests can confirm a played tone/DTMF/clip is actually produced and
 * detectable without a physical handset. DSP-domain only -- does not
 * exercise the analog codec path. */
void audio_set_test_loopback(bool on);
bool audio_test_loopback(void);

/* ---- Echo probe (local earpiece->mic path measurement) ----
 * Plays a short burst out a line's own earpiece and listens on that same
 * line's own mic, reporting where the burst comes back (bulk delay) and how
 * long it takes to decay (tail) -- the two numbers that size an echo
 * canceller (see firmware/components/aec/). This, not a live call's
 * round-trip, is what actually needs measuring: an AEC only ever models its
 * own device's earpiece->mic path, never the far end's. Run off-hook and
 * NOT in a call, so the only thing the mic can hear is this board's own
 * earpiece. */
typedef struct {
    bool     leak_detected; /* peak cleared 4x the ambient noise floor */
    bool     noise_steady;  /* the background noise held steady over its 1.5 s measurement */
    uint32_t noise_max_rms; /* loudest 100 ms block of that measurement */
    uint32_t noise_rms;     /* average of the 15 blocks: the floor the echo is judged against */
    int32_t  peak;
    double   delay_ms;      /* time from burst start to the return peak */
    double   tail_ms;       /* time from the peak until it decays back down */
} audio_echo_probe_t;

/* `cap_out`/`cap_out_n` are optional (pass NULL/0 to skip) -- if given, the
 * raw capture is also copied there (e.g. for plotting the envelope), up to
 * cap_out_n samples. Returns false only on a hard failure (no audio
 * captured at all, alloc/stream-buffer failure) -- a clean "no leak" result
 * still returns true, check out->leak_detected. */
bool audio_echo_probe(int line, uint32_t burst_hz, uint32_t burst_ms,
                       uint32_t listen_ms, int16_t *cap_out, size_t cap_out_n,
                       audio_echo_probe_t *out);

/* Lets the audio task pause itself (both I2S channels disabled, task asleep)
 * once every line is idle and nothing has used audio for 2s. The caller must
 * know the phones are all on-hook -- audio can't, since hook state comes from
 * the SLIC, not the codec. Pausing is automatically undone by anything that
 * asks for audio (a tone, a tap, an rx read), so allow=true is safe to leave
 * set; allow=false forces an immediate resume. */
void audio_allow_pause(bool allow);
bool audio_is_paused(void);

#ifdef __cplusplus
}
#endif
