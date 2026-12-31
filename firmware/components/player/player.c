#include "player.h"
#include "audio.h"
#include "storage.h"
#include "audio_convert.h"
#include "g711.h"
#include "ima_adpcm.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static const char *TAG = "player";

typedef struct {
    bool active;
    volatile bool stop_requested;
} line_state_t;

static line_state_t s_line[AUDIO_NUM_LINES];

/* Pause before a prompt or greeting starts, so nothing is missed while the
 * handset is still on its way to an ear. Applies to every clip started with a
 * done callback (prompts, greetings, voicemail playback); ringback clips and
 * chained follow-on clips start at once. */
#define PROMPT_LEAD_IN_MS 1500

typedef struct {
    int    line;
    char   name[STORAGE_MAX_NAME];
    bool   is_mp3;   /* decided in player_play(): sets the task's stack size */
    uint16_t lead_in_ms; /* wait this long first (usually PROMPT_LEAD_IN_MS): the caller may still be lifting the handset to an ear */
    bool   chained;  /* another clip follows at once: don't wait out the tail or silence the line */
    player_done_cb_t done_cb;
    void  *ctx;
    player_seg_t *segs;   /* player_play_segments(): pieces of the data chunk to play, in order (NULL = all of it) */
    size_t nsegs;
} play_args_t;

static void finish(int line, bool call_cb, player_done_cb_t cb, void *ctx)
{
    s_line[line].active = false;
    if (call_cb && cb) cb(line, ctx);
}

/* MP3 only: minimp3's sliding input window (play_mp3()). WAVs find their
 * "data" chunk by walking chunk headers (wav_walk()), so extra chunks such
 * as macOS afconvert's 4 KB "FLLR" filler cost a seek, not a buffer. */
#define HEADER_SCAN_BYTES 8192
/* One storage read per pass while playing a WAV: 1 KB is 64 ms of 8 kHz
 * 16-bit audio, 128 ms of µ-law. */
#define PLAYBACK_CHUNK_BYTES 1024
/* Stacks: an MP3 needs room for minimp3's ~16 KB decode local; a WAV only
 * reads, resamples and writes (FATFS on the SD card is the deepest call). */
#define STACK_MP3  28672
#define STACK_WAV  6144
/* Resample a read chunk this many input samples at a time. One pass over the
 * whole chunk needed a single 24 KB block for an 8 kHz clip (x6 to 48 kHz),
 * which a busy heap (MQTT connected, a few browsers) often doesn't have. */
#define RESAMPLE_IN_SAMPLES 256

#if defined(CONFIG_PLAYER_MP3)
/* Streams and decodes an MP3 frame-by-frame, reusing `buf` (already primed
 * with `have` bytes from the initial header scan -- unlike the WAV path,
 * which re-seeks to wav.data_offset and reads fresh, there's no header to
 * skip past here, so those same first bytes are exactly where decoding
 * starts) as a sliding input window up to HEADER_SCAN_BYTES capacity.
 * Mono only (matches the WAV path's `wav.channels != 1` rejection) -- our
 * own encode pipeline (gen_prompt.py) never produces anything else, and
 * downmixing an arbitrary stereo source isn't needed yet. Returns true if
 * playback ran to completion (not stopped, no decode error). */
static bool play_mp3(int line, storage_reader_t *rd, uint8_t *buf, size_t have,
                     volatile bool *stop_requested, const char *name)
{
    audio_mp3_decoder_t *dec = audio_mp3_decoder_create();
    if (!dec) {
        ESP_LOGE(TAG, "line %d: MP3 decoder alloc failed", line);
        return false;
    }

    size_t pos = 0; /* consumed offset within buf[0..have) */
    bool eof = false;
    bool decode_ok = true;
    bool rs_ready = false;
    bool need_resample = false;
    audio_resampler_t rs;
    int16_t pcm[AUDIO_CONVERT_MP3_MAX_SAMPLES];
    int16_t *resampled = NULL;
    size_t resampled_cap = 0;

    if (*stop_requested) {
        audio_mp3_decoder_destroy(dec);
        return false;
    }
    audio_tx_external(line, true);
    while (!*stop_requested) {
        if (pos > 0) {
            memmove(buf, buf + pos, have - pos);
            have -= pos;
            pos = 0;
        }
        if (have < HEADER_SCAN_BYTES && !eof) {
            size_t got = storage_read_chunk(rd, buf + have, HEADER_SCAN_BYTES - have);
            have += got;
            if (got == 0) eof = true;
        }
        if (have == 0) break; /* nothing left to decode */

        int out_channels = 0;
        uint32_t out_rate = 0;
        size_t consumed = 0;
        int samples = audio_mp3_decode_frame(dec, buf, have, pcm, &out_channels, &out_rate, &consumed);
        pos = consumed;

        if (consumed == 0 && samples <= 0) {
            /* Not enough buffered for even one frame, even after topping
             * up to a full HEADER_SCAN_BYTES window -- either truly done
             * (eof) or a real frame here is implausibly large. Either way,
             * this stream has nothing more usable to offer. */
            break;
        }
        if (samples <= 0) continue; /* skipped ID3/garbage -- no audio this round */

        if (out_channels != 1) {
            ESP_LOGW(TAG, "line %d: '%s' is %d-channel MP3, only mono is supported",
                     line, name, out_channels);
            decode_ok = false;
            break;
        }
        if (!rs_ready) {
            need_resample = (out_rate != audio_sample_rate());
            if (need_resample) {
                audio_resampler_init(&rs, out_rate, audio_sample_rate());
                resampled_cap = audio_resampler_max_out(&rs, RESAMPLE_IN_SAMPLES);
                resampled = malloc(resampled_cap * sizeof(int16_t));
                if (!resampled) {
                    ESP_LOGE(TAG, "line %d: resample buffer alloc failed", line);
                    decode_ok = false;
                    break;
                }
                ESP_LOGI(TAG, "line %d: '%s' is %u Hz, resampling to device rate %u Hz",
                         line, name, (unsigned)out_rate, (unsigned)audio_sample_rate());
            }
            rs_ready = true;
        }

        /* Same small-piece resampling as the WAV path (RESAMPLE_IN_SAMPLES). */
        for (size_t in_off = 0; in_off < (size_t)samples && !*stop_requested; ) {
            size_t in_n = (size_t)samples - in_off;
            int16_t *out_pcm = pcm + in_off;
            size_t n_samples = in_n;
            if (need_resample) {
                if (in_n > RESAMPLE_IN_SAMPLES) in_n = RESAMPLE_IN_SAMPLES;
                n_samples = audio_resampler_push(&rs, out_pcm, in_n, resampled, resampled_cap);
                out_pcm = resampled;
            }
            in_off += in_n;
            size_t sent = 0;
            while (sent < n_samples && !*stop_requested) {
                size_t wrote = audio_ext_write(line, out_pcm + sent, n_samples - sent);
                if (wrote == 0) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
                sent += wrote;
            }
        }
    }
    free(resampled);
    audio_mp3_decoder_destroy(dec);

    bool stopped = *stop_requested;
    if (!stopped) {
        /* let what's still queued in the ext stream buffer actually play
         * out before switching the line's audio source away -- same
         * settle delay the WAV path uses. */
        vTaskDelay(pdMS_TO_TICKS(120));
        audio_tx_silence(line);
    }
    /* Stopped: whoever stopped us already owns the line's audio (see the
     * matching comment in play_task()). */
    return !stopped && decode_ok;
}
#endif /* CONFIG_PLAYER_MP3 */

/* ---- reading ahead ----
 * The line's audio queue holds only 80 ms. A storage read that stalls longer
 * gaps the audio: on SPIFFS (256-byte pages) a file's first index page covers
 * about 25 KB, and finding the next one means searching the partition -- on a
 * full "storage" partition long enough to be heard, 1.6 s into a 16-bit clip
 * ("the number you ... dialed"). So a WAV is read by its own small task into
 * PREFETCH_BYTES of buffer while the player plays from it.
 *
 * Playing pieces of a voice pack (player_play_segments()) needs it most: every
 * jump to another word is such a search, 100-250 ms on payphone and maxphone,
 * heard as a gap before nearly every word of the weather report. The task makes
 * the jumps too, while the word before is still playing. */
#define PREFETCH_BYTES 6144
#define PREFETCH_STACK 5120
#define SLOW_READ_MS   60
/* Below the player (tskIDLE_PRIORITY + 3). A SPIFFS index search is CPU work,
 * not waiting: a reader above the player kept it off the CPU for the whole
 * ~200 ms search, and the line ran dry anyway ("we're sorry <gap> the number"). */
#define PREFETCH_PRIORITY (tskIDLE_PRIORITY + 2)
/* Let this much be read before the sound starts (or the whole clip, if shorter). */
#define PREFILL_BYTES  2048

typedef struct {
    storage_reader_t    *rd;
    const player_seg_t  *segs;         /* the pieces to read, back to back into sb */
    size_t               nsegs;
    uint32_t             data_offset, data_bytes;   /* the WAV's audio in the file */
    StreamBufferHandle_t sb;
    volatile bool       *stop;
    volatile bool        eof;
    SemaphoreHandle_t    done;
    int                  line;
} prefetch_t;

/* Bytes piece `s` really has: 0 if it starts past the end. The reader and the player must agree on this. */
static size_t seg_bytes(const player_seg_t *s, uint32_t data_bytes)
{
    if (s->off >= data_bytes) return 0;
    return s->len < data_bytes - s->off ? s->len : data_bytes - s->off;
}

static void prefetch_task(void *arg)
{
    prefetch_t *pf = arg;
    uint8_t tmp[512];
    size_t at = 0, si = 0, remaining = 0;
    bool jump = false;
    while (!*pf->stop) {
        if (remaining == 0) {
            if (si == pf->nsegs) break;
            remaining = seg_bytes(&pf->segs[si++], pf->data_bytes);
            jump = true;
            continue;
        }
        size_t want = remaining < sizeof(tmp) ? remaining : sizeof(tmp);
        int64_t t0 = esp_timer_get_time();
        if (jump && storage_read_seek(pf->rd, pf->data_offset + pf->segs[si - 1].off) != ESP_OK) break;
        jump = false;
        size_t got = storage_read_chunk(pf->rd, tmp, want);
        int64_t ms = (esp_timer_get_time() - t0) / 1000;
        if (ms >= SLOW_READ_MS)
            ESP_LOGI(TAG, "line %d: storage read took %lld ms at %u bytes into the audio (read ahead covers it)",
                     pf->line, (long long)ms, (unsigned)at);
        if (got == 0) break;
        remaining -= got;
        at += got;
        for (size_t sent = 0; sent < got && !*pf->stop; )
            sent += xStreamBufferSend(pf->sb, tmp + sent, got - sent, pdMS_TO_TICKS(50));
    }
    pf->eof = true;
    xSemaphoreGive(pf->done);
    vTaskDelete(NULL);
}

/* Fills dst with `want` bytes from the read-ahead buffer; fewer only at the end of the audio. */
static size_t prefetch_read(prefetch_t *pf, uint8_t *dst, size_t want)
{
    size_t have = 0;
    while (have < want && !*pf->stop) {
        bool eof = pf->eof;
        size_t n = xStreamBufferReceive(pf->sb, dst + have, want - have, pdMS_TO_TICKS(20));
        have += n;
        if (n == 0 && eof && xStreamBufferBytesAvailable(pf->sb) == 0) break;
    }
    return have;
}

/* Finds a WAV's "fmt " and "data" chunks by reading chunk headers and
 * seeking past everything else, so a big filler chunk costs nothing. Leaves
 * the reader at the start of the audio. */
static bool wav_walk(storage_reader_t *rd, audio_wav_info_t *out)
{
    uint8_t h[16];
    memset(out, 0, sizeof(*out));
    if (storage_read_chunk(rd, h, 12) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4))
        return false;
    size_t pos = 12;
    bool have_fmt = false;
    for (int guard = 0; guard < 32; guard++) {
        if (storage_read_chunk(rd, h, 8) != 8) return false;
        uint32_t sz = (uint32_t)h[4] | (uint32_t)h[5] << 8 | (uint32_t)h[6] << 16 | (uint32_t)h[7] << 24;
        pos += 8;
        if (!memcmp(h, "data", 4)) {
            out->data_offset = (uint32_t)pos;
            out->data_bytes = sz;
            return have_fmt;
        }
        if (!memcmp(h, "fmt ", 4) && sz >= 16) {
            if (storage_read_chunk(rd, h, 16) != 16) return false;
            out->audio_format    = (uint16_t)(h[0] | h[1] << 8);
            out->channels        = (uint16_t)(h[2] | h[3] << 8);
            out->sample_rate     = (uint32_t)h[4] | (uint32_t)h[5] << 8 | (uint32_t)h[6] << 16 | (uint32_t)h[7] << 24;
            out->bits_per_sample = (uint16_t)(h[14] | h[15] << 8);
            have_fmt = true;
        }
        pos += sz + (sz & 1);   /* chunks are word-aligned */
        if (storage_read_seek(rd, pos) != ESP_OK) return false;
    }
    return false;
}

/* A pause between the pieces of player_play_segments(), as silence at the
 * device rate, so the next piece starts on time rather than early. */
static void write_silence(int line, uint32_t ms)
{
    static const int16_t zeros[128];
    size_t left = (size_t)((uint64_t)ms * audio_sample_rate() / 1000);
    while (left > 0 && !s_line[line].stop_requested) {
        size_t n = left < 128 ? left : 128;
        size_t wrote = audio_ext_write(line, zeros, n);
        if (wrote == 0) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
        left -= wrote;
    }
}

static void play_task(void *arg)
{
    play_args_t *a = (play_args_t *)arg;
    int line = a->line;
    bool ok = false;
    storage_reader_t rd = { 0 };
    uint8_t *buf = malloc(a->is_mp3 ? HEADER_SCAN_BYTES : PLAYBACK_CHUNK_BYTES);
    if (!buf) {
        ESP_LOGE(TAG, "line %d: buffer alloc failed", line);
        goto out;
    }

    for (int waited = 0; waited < a->lead_in_ms && !s_line[line].stop_requested; waited += 20)
        vTaskDelay(pdMS_TO_TICKS(20));
    if (s_line[line].stop_requested) goto out;

    if (storage_read_open(a->name, &rd) != ESP_OK) {
        ESP_LOGW(TAG, "line %d: '%s' not found in storage", line, a->name);
        goto out;
    }

    {
#if defined(CONFIG_PLAYER_MP3)
        if (a->is_mp3) {
            size_t scanned = storage_read_chunk(&rd, buf, HEADER_SCAN_BYTES);
            ok = play_mp3(line, &rd, buf, scanned, &s_line[line].stop_requested, a->name);
            goto out;
        }
#endif

        audio_wav_info_t wav;
        if (!wav_walk(&rd, &wav) || wav.channels != 1 ||
            !((wav.audio_format == 1 && wav.bits_per_sample == 16) ||
              (wav.audio_format == 7 && wav.bits_per_sample == 8) ||
              (wav.audio_format == IMA_PACK_FORMAT && wav.bits_per_sample == 4))) {
            ESP_LOGW(TAG, "line %d: '%s' isn't a mono 16-bit PCM or 8-bit u-law WAV",
                     line, a->name);
            goto out;
        }
        bool ulaw = (wav.audio_format == 7);
        bool ima = (wav.audio_format == IMA_PACK_FORMAT);   /* the half-size voice pack */
        bool need_resample = (wav.sample_rate != audio_sample_rate());
        audio_resampler_t rs;
        int16_t *resampled = NULL;
        size_t resampled_cap = 0;
        if (need_resample) {
            audio_resampler_init(&rs, wav.sample_rate, audio_sample_rate());
            resampled_cap = audio_resampler_max_out(&rs, RESAMPLE_IN_SAMPLES);
            resampled = malloc(resampled_cap * sizeof(int16_t));
            if (!resampled) {
                ESP_LOGE(TAG, "line %d: resample buffer alloc failed", line);
                goto out;
            }
            ESP_LOGI(TAG, "line %d: '%s' is %u Hz, resampling to device rate %u Hz",
                     line, a->name, (unsigned)wav.sample_rate, (unsigned)audio_sample_rate());
        }
        if (storage_read_seek(&rd, wav.data_offset) != ESP_OK) {
            ESP_LOGW(TAG, "line %d: seek to data chunk failed", line);
            free(resampled);
            goto out;
        }

        if (s_line[line].stop_requested) {
            free(resampled);
            goto out;
        }
        player_seg_t whole = { 0, wav.data_bytes, 0 };
        const player_seg_t *segs = a->segs ? a->segs : &whole;
        size_t nsegs = a->segs ? a->nsegs : 1;
        prefetch_t pf = { .rd = &rd, .segs = segs, .nsegs = nsegs, .data_offset = wav.data_offset,
                          .data_bytes = wav.data_bytes, .stop = &s_line[line].stop_requested, .line = line };
        bool prefetching = false;
        {
            pf.sb = xStreamBufferCreate(PREFETCH_BYTES, 1);
            pf.done = xSemaphoreCreateBinary();
            prefetching = pf.sb && pf.done &&
                          xTaskCreate(prefetch_task, "player_rd", PREFETCH_STACK, &pf, PREFETCH_PRIORITY, NULL) == pdPASS;
            if (!prefetching) {
                ESP_LOGW(TAG, "line %d: no memory to read ahead: reading directly", line);
                if (pf.sb) vStreamBufferDelete(pf.sb);
                if (pf.done) vSemaphoreDelete(pf.done);
                pf.sb = NULL; pf.done = NULL;
            }
        }
        if (prefetching) {
            for (int w = 0; w < 30 && !pf.eof && xStreamBufferBytesAvailable(pf.sb) < PREFILL_BYTES &&
                            !s_line[line].stop_requested; w++)
                vTaskDelay(pdMS_TO_TICKS(10));
        }
        audio_tx_external(line, true);
        uint32_t gaps = audio_ext_underruns(line);
        size_t played = 0;   /* data bytes handed to the line, for where a gap happened */
        uint32_t bytes_per_s = ima ? wav.sample_rate / 2 : wav.sample_rate * (ulaw ? 1 : 2);
        for (size_t si = 0; si < nsegs && !s_line[line].stop_requested; si++) {
            size_t remaining = seg_bytes(&segs[si], wav.data_bytes);
            if (remaining == 0) continue;
            ima_state_t ima_st = { 0 };   /* each clip starts afresh */
            if (a->segs && !prefetching && storage_read_seek(&rd, wav.data_offset + segs[si].off) != ESP_OK) break;
            while (remaining > 0 && !s_line[line].stop_requested) {
                /* u-law: read bytes into the top half, expand to 16-bit in place
                 * (writing sample i never reaches a byte not yet read). ADPCM the same way,
                 * from the last quarter: a byte is two samples. */
                size_t cap = ima ? PLAYBACK_CHUNK_BYTES / 4 : ulaw ? PLAYBACK_CHUNK_BYTES / 2 : PLAYBACK_CHUNK_BYTES;
                size_t want = (remaining < cap) ? remaining : cap;
                uint8_t *dst = buf + (ima || ulaw ? PLAYBACK_CHUNK_BYTES - cap : 0);
                size_t got = prefetching ? prefetch_read(&pf, dst, want) : storage_read_chunk(&rd, dst, want);
                if (got == 0) break; /* short file vs. its own data_bytes header field */
                remaining -= got;
                played += got;
                uint32_t g = audio_ext_underruns(line);
                if (g != gaps) {
                    /* The line ran out of audio: heard as a hiccup. Say where, to tell a slow read from anything else. */
                    ESP_LOGW(TAG, "line %d: '%s' ran dry for %u frame%s near %u ms", line, a->name, (unsigned)(g - gaps),
                             g - gaps == 1 ? "" : "s", bytes_per_s ? (unsigned)((uint64_t)played * 1000 / bytes_per_s) : 0);
                    gaps = g;
                }

                size_t in_total;
                if (ima) {
                    ima_decode(&ima_st, dst, got, (int16_t *)buf);
                    in_total = got * 2;
                } else if (ulaw) {
                    int16_t *pcm16 = (int16_t *)buf;
                    for (size_t i = 0; i < got; i++) pcm16[i] = ulaw_decode(dst[i]);
                    in_total = got;
                } else {
                    in_total = got / sizeof(int16_t); /* drops a possible odd trailing byte */
                }
                const int16_t *in = (const int16_t *)buf;
                for (size_t in_off = 0; in_off < in_total && !s_line[line].stop_requested; ) {
                    size_t in_n = in_total - in_off;
                    const int16_t *pcm = in + in_off;
                    size_t n_samples = in_n;
                    if (need_resample) {
                        if (in_n > RESAMPLE_IN_SAMPLES) in_n = RESAMPLE_IN_SAMPLES;
                        n_samples = audio_resampler_push(&rs, pcm, in_n, resampled, resampled_cap);
                        pcm = resampled;
                    }
                    in_off += in_n;
                    size_t sent = 0;
                    while (sent < n_samples && !s_line[line].stop_requested) {
                        size_t wrote = audio_ext_write(line, pcm + sent, n_samples - sent);
                        if (wrote == 0) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
                        sent += wrote;
                    }
                }
            }
            write_silence(line, segs[si].gap_ms);
        }
        if (prefetching) {
            /* The reader must be done with `rd` before it's closed: stop it if it's still going. */
            if (xSemaphoreTake(pf.done, 0) != pdTRUE) {
                volatile bool halt = true;
                pf.stop = &halt;
                xSemaphoreTake(pf.done, portMAX_DELAY);   /* its send times out within 50 ms and sees the stop */
            }
            vStreamBufferDelete(pf.sb);
            vSemaphoreDelete(pf.done);
        }
        free(resampled);
        bool stopped = s_line[line].stop_requested;
        if (!stopped && !a->chained) {
            /* let what's still queued in the ext stream buffer actually
             * play out before switching the line's audio source away. */
            vTaskDelay(pdMS_TO_TICKS(120));
            audio_tx_silence(line);
        }
        /* Stopped: leave the line's audio alone. The FSM stops a clip and
         * sets the line's next source in the same step (bridging a
         * barged-in call, dial tone after a quick re-pickup), and this
         * lower-priority task only notices the stop afterwards -- silencing
         * here used to cut that new audio off, e.g. one-way audio when
         * picking up during the answering machine's greeting. */
        ok = !stopped;
    }

out:
    storage_read_close(&rd);
    free(buf);
    /* A clip that failed (no memory, a bad file) still has to end: without
     * the callback the phone sits in "playing" forever. Only a deliberate
     * stop stays silent -- whoever stopped it has moved the line on. */
    finish(line, ok || !s_line[line].stop_requested, a->done_cb, a->ctx);
    free(a->segs);
    free(a);
    vTaskDelete(NULL);
}

static esp_err_t play_start(int line, const char *storage_name, player_done_cb_t done_cb, void *ctx,
                            bool chained, uint16_t lead_in_ms, const player_seg_t *segs, size_t nsegs);

esp_err_t player_play(int line, const char *storage_name, player_done_cb_t done_cb, void *ctx)
{
    return play_start(line, storage_name, done_cb, ctx, false, done_cb != NULL ? PROMPT_LEAD_IN_MS : 0, NULL, 0);
}

esp_err_t player_play_lead(int line, const char *storage_name, uint16_t lead_in_ms, player_done_cb_t done_cb, void *ctx)
{
    return play_start(line, storage_name, done_cb, ctx, false, lead_in_ms, NULL, 0);
}

esp_err_t player_play_now(int line, const char *storage_name, player_done_cb_t done_cb, void *ctx)
{
    return play_start(line, storage_name, done_cb, ctx, false, 0, NULL, 0);
}

esp_err_t player_play_chained(int line, const char *storage_name, player_done_cb_t done_cb, void *ctx)
{
    return play_start(line, storage_name, done_cb, ctx, true, 0, NULL, 0);
}

esp_err_t player_play_segments(int line, const char *storage_name, const player_seg_t *segs, size_t nsegs,
                               player_done_cb_t done_cb, void *ctx)
{
    if (!segs || nsegs == 0) return ESP_ERR_INVALID_ARG;
    return play_start(line, storage_name, done_cb, ctx, false, done_cb != NULL ? PROMPT_LEAD_IN_MS : 0, segs, nsegs);
}

esp_err_t player_play_segments_lead(int line, const char *storage_name, const player_seg_t *segs, size_t nsegs,
                                    uint16_t lead_in_ms, player_done_cb_t done_cb, void *ctx)
{
    if (!segs || nsegs == 0) return ESP_ERR_INVALID_ARG;
    return play_start(line, storage_name, done_cb, ctx, false, lead_in_ms, segs, nsegs);
}

static player_alt_fn s_alt;
void player_set_alt(player_alt_fn fn) { s_alt = fn; }

static esp_err_t play_start(int line, const char *storage_name, player_done_cb_t done_cb, void *ctx,
                            bool chained, uint16_t lead_in_ms, const player_seg_t *segs, size_t nsegs)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return ESP_ERR_INVALID_ARG;
    /* The board's own prompts may be spoken from the voice pack, in its language. */
    char alt[STORAGE_MAX_NAME];
    player_seg_t alt_segs[PLAYER_ALT_SEGS];
    size_t alt_n = !segs && s_alt ? s_alt(storage_name, alt, sizeof(alt), alt_segs) : 0;
    if (alt_n) {
        storage_name = alt;
        segs = alt_segs;
        nsegs = alt_n;
    }
    /* A clip that was told to stop may still be winding down: its reader can be inside a storage
     * read that takes 200 ms or more, longer than the callers' own waits. Give it time to go,
     * so the new clip plays, where it used to be refused. */
    for (int waited = 0; s_line[line].active && s_line[line].stop_requested && waited < 600; waited += 5)
        vTaskDelay(pdMS_TO_TICKS(5) ? pdMS_TO_TICKS(5) : 1);
    if (s_line[line].active) return ESP_ERR_INVALID_STATE;

    /* Existence pre-check, so a missing clip fails synchronously here
     * instead of after already spawning the play task. Probes with
     * storage_read_open() itself rather than re-deriving its fallback
     * chain (writable storage -- SD or internal, whichever actually has
     * the file -- then the read-only bundled defaults) via storage_list()
     * calls: that used to be two separate, independently-maintained checks,
     * and they drifted out of sync twice. First: storage_list() alone
     * missed anything that only existed in `bundled` (e.g. a clip baked in
     * at build time but never uploaded), 404ing even operator.wav despite
     * storage_read_open() reading it fine. Fixed by also checking
     * storage_list_bundled() -- but that fix kept the same underlying
     * flaw: storage_list() alone only reports whichever ONE writable
     * backend (SD or internal) is currently active, not the fallback
     * across both storage_read_open() actually does. Confirmed live: every
     * clip (which by design always lives on internal flash, specifically
     * so it survives an SD card being inserted/removed -- see storage.c)
     * became unplayable via this check the moment an SD card was mounted,
     * even though storage_read_open() could still read it fine. */
    storage_reader_t probe = {0};
    if (storage_read_open(storage_name, &probe) != ESP_OK) return ESP_ERR_NOT_FOUND;
    /* Peek at the first bytes: only an MP3 needs minimp3's big stack. */
    uint8_t head[12] = {0};
    size_t head_n = storage_read_chunk(&probe, head, sizeof(head));
    storage_read_close(&probe);
    bool is_mp3 = false;
#if defined(CONFIG_PLAYER_MP3)
    is_mp3 = audio_convert_mp3_magic(head, head_n);
#else
    (void)head_n;
#endif

    play_args_t *a = malloc(sizeof(*a));
    if (!a) return ESP_ERR_NO_MEM;
    a->line = line;
    strncpy(a->name, storage_name, sizeof(a->name) - 1);
    a->name[sizeof(a->name) - 1] = 0;
    a->done_cb = done_cb;
    a->ctx = ctx;
    a->is_mp3 = is_mp3;
    a->chained = chained && !is_mp3;
    a->lead_in_ms = lead_in_ms;
    a->segs = NULL;
    a->nsegs = 0;
    if (segs) {
        if (is_mp3) { free(a); return ESP_ERR_NOT_SUPPORTED; }
        a->segs = malloc(nsegs * sizeof(*segs));
        if (!a->segs) { free(a); return ESP_ERR_NO_MEM; }
        memcpy(a->segs, segs, nsegs * sizeof(*segs));
        a->nsegs = nsegs;
    }

    s_line[line].active = true;
    s_line[line].stop_requested = false;

    /* Only an MP3 pays for minimp3's ~16 KB decode local (see
     * player/Kconfig): a 28 KB stack for every clip, WAVs included, was the
     * biggest single allocation on the board and left a clip one
     * fragmented heap away from not playing at all. */
    const uint32_t stack_bytes = is_mp3 ? STACK_MP3 : STACK_WAV;
    if (xTaskCreate(play_task, "player", stack_bytes, a, tskIDLE_PRIORITY + 3, NULL) != pdPASS) {
        s_line[line].active = false;
        free(a->segs);
        free(a);
        return ESP_FAIL;
    }
    return ESP_OK;
}

void player_stop(int line)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    s_line[line].stop_requested = true;
}

void player_stop_and_wait(int line, uint32_t wait_ms)
{
    if (line < 0 || line >= AUDIO_NUM_LINES || !s_line[line].active) return;
    s_line[line].stop_requested = true;
    for (uint32_t waited = 0; s_line[line].active && waited < wait_ms; waited += 5) {
        vTaskDelay(pdMS_TO_TICKS(5) ? pdMS_TO_TICKS(5) : 1);
    }
}
