#include "rtp.h"
#include "rtp_event.h"
#include "g711.h"
#include "dtmf.h"
#include "audio.h"
#include "aec.h"
#include "board.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_system.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "lwip/sockets.h"
#include <string.h>
#include <errno.h>
#include "esp_heap_caps.h"
#include <stdlib.h>
#include <stdio.h>
#include <sys/time.h>

static const char *TAG = "rtp";

/* 20 ms packets: 160 samples @ 8 kHz = 160 µ-law bytes; 960 samples @ 48 kHz. */
#define PTIME_MS       20
#define SAMPLES_8K     160
#define SAMPLES_48K    960
#define DECIM          6            /* 48000 / 8000 */
#define RTP_HDR_LEN    12
#define RTP_PT_PCMU    0

/* Temporary diagnostic: log why RTP sends fail (errno, free memory, Wi-Fi
 * signal) and a summary at the end of each call. Set to 0 to remove it. */
#define RTP_SEND_DIAG  1
/* RFC 4733 digits (see rtp_send_event()): each one is EV_ACTIVE_TICKS event
 * packets (100 ms), EV_END_TICKS end packets, then EV_GAP_TICKS of plain
 * audio so back-to-back digits stay distinct. One tick = one 20 ms packet. */
#define EV_ACTIVE_TICKS 5
#define EV_END_TICKS    3
#define EV_GAP_TICKS    3
#define EV_QUEUE_LEN    16
#define EV_INBAND_AMP   0.35f   /* in-band fallback burst level (0..1 of full scale) */

typedef enum { EV_IDLE = 0, EV_ACTIVE, EV_END, EV_GAP } ev_phase_t;

typedef struct {
    volatile bool active;
    int          sock;
    struct sockaddr_in remote;   /* where we send: the SDP's address */
    /* Hold (rtp_set_direction()): with send off the tx task keeps its pace
     * and reads the mic but sends nothing; with recv off rx drops packets. */
    volatile bool send_on, recv_on;
    /* Bumped by rtp_set_remote(), so rx_task re-latches its source. */
    volatile uint32_t remote_gen;
    /* RTCP (RFC 3550 6) on the next port up, both ways: the tx task polls
     * for reports and sends ours every few seconds. sq is the received
     * stream's tracking (rx task writes; the tx task reads it, racily, for
     * the report). */
    int          rtcp_sock;
    struct sockaddr_in rtcp_remote;
    rtp_seq_state_t sq;
    uint32_t     tx_octets;
    uint32_t     tx_pkts_at_report;
    uint32_t     peer_lsr;         /* the far end's last SR, NTP middle 32 bits; 0 = none */
    int64_t      peer_lsr_us;      /* when it came */
    uint16_t     local_port;
    /* tx RTP state */
    uint16_t     seq;
    uint32_t     ts;
    uint32_t     ssrc;
    /* downsample carry (uplink 48k->8k) */
    int32_t      dn_acc;
    uint32_t     dn_n;
    /* upsample continuity (downlink 8k->48k) */
    int16_t      up_prev;
    bool         up_primed;
    TaskHandle_t tx_task;
    TaskHandle_t rx_task;
    rtp_stats_t  st;           /* counters; written by the tasks, read racily (display only) */
#if RTP_SEND_DIAG
    /* Why sendto() failed (temporary diagnostic, see RTP_SEND_DIAG). */
    uint16_t     sf_nomem, sf_again, sf_other, sf_logged;
    int          sf_other_errno;
    uint16_t     sf_run, sf_longest_run;
#endif
    int64_t      start_us;
    /* RFC 4733 sender (tx_task only, apart from the queue). event_pt is the
     * telephone-event payload type the far end offered, -1 for none (then
     * digits go in-band). The queue is made on the first rtp_start() and kept:
     * voip_send_dtmf() can race a hang-up, and a queue that's never deleted
     * can't be used after it's freed. */
    volatile int event_pt;
    QueueHandle_t evq;
    ev_phase_t   ev_phase;
    uint8_t      ev_tick;
    uint8_t      ev_code;
    bool         ev_inband;
    uint32_t     ev_ts;
    tone_osc_t   ev_osc;
} rtp_line_t;

static rtp_line_t s_rtp[AUDIO_NUM_LINES] = {
    [0 ... AUDIO_NUM_LINES - 1] = { .event_pt = -1, .sock = -1, .rtcp_sock = -1 },
};

void rtp_set_remote(int line, const char *remote_ip, uint16_t remote_port)
{
    if (line < 0 || line >= AUDIO_NUM_LINES || !remote_ip || !remote_port) return;
    rtp_line_t *r = &s_rtp[line];
    uint32_t addr = inet_addr(remote_ip);
    if (r->remote.sin_addr.s_addr == addr && r->remote.sin_port == htons(remote_port)) return;
    /* The tx task may send one packet to half the change: harmless. */
    r->remote.sin_addr.s_addr = addr;
    r->remote.sin_port = htons(remote_port);
    r->rtcp_remote.sin_addr.s_addr = addr;
    r->rtcp_remote.sin_port = htons(remote_port + 1);
    r->remote_gen++;
    ESP_LOGI(TAG, "line %d: media now goes to %s:%u", line, remote_ip, remote_port);
}

void rtp_set_direction(int line, bool send, bool recv)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    rtp_line_t *r = &s_rtp[line];
    if (r->send_on == send && r->recv_on == recv) return;
    r->send_on = send;
    r->recv_on = recv;
    ESP_LOGI(TAG, "line %d: media %s", line,
             send && recv ? "both ways" : send ? "send only" : recv ? "receive only (on hold)" : "off (on hold)");
}

void rtp_set_event_pt(int line, int pt)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    s_rtp[line].event_pt = (pt >= 0 && pt <= 127) ? pt : -1;
}

esp_err_t rtp_send_event(int line, uint8_t event)
{
    if (line < 0 || line >= AUDIO_NUM_LINES || event > 15) return ESP_ERR_INVALID_ARG;
    rtp_line_t *r = &s_rtp[line];
    if (!r->active || !r->evq) return ESP_ERR_INVALID_STATE;
    return xQueueSend(r->evq, &event, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

/* One 20 ms tick of the digit sender. Called once per packet with the audio
 * payload already encoded; either leaves it alone (send audio as usual) or
 * builds an event packet into evpkt and returns true (send that instead). The
 * in-band fallback overwrites the audio payload with the tone or silence and
 * returns false. r->ts is the timestamp this tick's packet carries. */
static bool event_tick(rtp_line_t *r, uint8_t *payload, uint8_t *evpkt)
{
    if (r->ev_phase == EV_IDLE) {
        uint8_t code;
        if (!r->evq || xQueueReceive(r->evq, &code, 0) != pdTRUE) return false;
        r->ev_code = code;
        r->ev_ts = r->ts;
        r->ev_tick = 0;
        r->ev_inband = r->event_pt < 0;
        if (r->ev_inband) {
            char key = rtp_event_key(code);
            if (!key || !dtmf_make_osc(&r->ev_osc, 8000, key, EV_INBAND_AMP)) return false;
        }
        r->ev_phase = EV_ACTIVE;
    }

    switch (r->ev_phase) {
    case EV_ACTIVE:
        if (r->ev_inband) {
            int16_t pcm[SAMPLES_8K];
            tone_osc_fill(&r->ev_osc, pcm, SAMPLES_8K);
            for (size_t i = 0; i < SAMPLES_8K; i++) payload[i] = ulaw_encode(pcm[i]);
        } else {
            rtp_build_event(evpkt, r->seq, r->ev_ts, r->ssrc, (uint8_t)r->event_pt, r->ev_tick == 0,
                            r->ev_code, false, RTP_EVENT_VOLUME,
                            (uint16_t)(SAMPLES_8K * (r->ev_tick + 1)));
        }
        if (++r->ev_tick == EV_ACTIVE_TICKS) { r->ev_phase = EV_END; r->ev_tick = 0; }
        return !r->ev_inband;
    case EV_END:
        if (r->ev_inband) {
            /* In-band: 60 ms of silence after the burst, then back to audio. */
            for (size_t i = 0; i < SAMPLES_8K; i++) payload[i] = ulaw_encode(0);
            if (++r->ev_tick == EV_END_TICKS) r->ev_phase = EV_IDLE;
            return false;
        }
        /* Repeated so one lost packet can't leave the digit held down. */
        rtp_build_event(evpkt, r->seq, r->ev_ts, r->ssrc, (uint8_t)r->event_pt, false,
                        r->ev_code, true, RTP_EVENT_VOLUME,
                        (uint16_t)(SAMPLES_8K * EV_ACTIVE_TICKS));
        if (++r->ev_tick == EV_END_TICKS) { r->ev_phase = EV_GAP; r->ev_tick = 0; }
        return true;
    case EV_GAP:
        if (++r->ev_tick == EV_GAP_TICKS) r->ev_phase = EV_IDLE;
        return false;
    default:
        return false;
    }
}

/* ---- Optional jitter buffer (Diagnostics -> Call diagnostics, off by default) ----
 * Without it, each packet is played the moment it arrives, so a Wi-Fi gap
 * longer than ~20-40 ms plays as silence and the burst after it overflows the
 * playback buffer: a skip every second or two on a busy network. With it, the
 * µ-law packets wait here in sequence order and are played at the earpiece's
 * pace: it starts after a 60 ms head start, adds 20 ms (up to 160 ms) each
 * time it runs dry, and gives 20 ms back after 10 s without running dry. A
 * missing packet is replaced by the last one, halved in level each time.
 * Memory: ~2 KB per line, allocated by rx_task only while a call runs. */
#define JB_KEY         "jitbuf"
#define JB_SLOTS       10                      /* 200 ms of 20 ms packets */
#define JB_MIN_TARGET  3                       /* 60 ms head start */
#define JB_MAX_TARGET  8                       /* 160 ms */
#define JB_EXT_KEEP    (SAMPLES_48K * 3 / 2)   /* keep ~30 ms queued for the audio task */
#define JB_CALM_US     10000000LL              /* 10 s without running dry: shrink by one packet */

typedef struct {
    uint16_t seq;
    bool     full;
    uint8_t  ulaw[SAMPLES_8K];
} jb_slot_t;

typedef struct {
    jb_slot_t slot[JB_SLOTS];
    int16_t   last[SAMPLES_8K];  /* the last frame played, for concealment */
    uint16_t  next;              /* next sequence number to play */
    uint16_t  top;               /* one past the highest sequence number received */
    bool      started, playing;
    uint8_t   target;            /* packets to collect before playing */
    int64_t   calm_since_us;
} jitbuf_t;

static inline uint16_t jb_depth(const jitbuf_t *jb) { return (uint16_t)(jb->top - jb->next); }

/* Store one packet (exactly SAMPLES_8K µ-law bytes). */
static void jb_put(rtp_line_t *r, jitbuf_t *jb, uint16_t seq, const uint8_t *pl)
{
    if (!jb->started) {
        jb->started = true;
        jb->next = jb->top = seq;
    }
    int16_t d = (int16_t)(seq - jb->next);
    if (d < 0) return;                          /* already played or concealed: too late */
    if (d >= JB_SLOTS) {                        /* far ahead: let the oldest go */
        uint16_t new_next = (uint16_t)(seq - (JB_SLOTS - 1));
        while (jb->next != new_next) {
            jb->slot[jb->next % JB_SLOTS].full = false;
            jb->next++;
            r->st.jb_skipped++;
        }
        if ((int16_t)(jb->top - jb->next) < 0) jb->top = jb->next;
    }
    jb_slot_t *sl = &jb->slot[seq % JB_SLOTS];
    sl->seq = seq;
    sl->full = true;
    memcpy(sl->ulaw, pl, SAMPLES_8K);
    if ((int16_t)(seq + 1 - jb->top) > 0) jb->top = (uint16_t)(seq + 1);
}

/* 8 kHz -> 48 kHz (the same linear interpolation as the direct path) and queue it. */
static void jb_play8k(rtp_line_t *r, int line, const int16_t *pcm, int16_t *out)
{
    size_t oo = 0;
    for (int i = 0; i < SAMPLES_8K; i++) {
        int16_t cur = pcm[i];
        if (!r->up_primed) { r->up_prev = cur; r->up_primed = true; }
        for (int k = 0; k < DECIM; k++)
            out[oo++] = (int16_t)(r->up_prev + (int32_t)(cur - r->up_prev) * k / DECIM);
        r->up_prev = cur;
    }
    if (audio_ext_write_downlink(line, out, oo) < oo) r->st.dl_drops++;
}

static void jb_conceal(rtp_line_t *r, int line, jitbuf_t *jb, int16_t *out)
{
    for (int i = 0; i < SAMPLES_8K; i++) jb->last[i] /= 2;
    jb_play8k(r, line, jb->last, out);
    r->st.jb_concealed++;
}

/* Called after every recv (a packet, or the 10 ms timeout): keep the earpiece fed. */
static void jb_service(rtp_line_t *r, int line, jitbuf_t *jb, int16_t *out)
{
    int64_t now = esp_timer_get_time();
    if (!jb->playing) {
        if (!jb->started || jb_depth(jb) < jb->target) return;
        jb->playing = true;
    }
    while (audio_ext_queued(line) < JB_EXT_KEEP) {
        if (jb_depth(jb) == 0) {                /* ran dry: collect a bigger head start */
            jb_conceal(r, line, jb, out);
            jb->playing = false;
            r->st.jb_rebuffers++;
            if (jb->target < JB_MAX_TARGET) jb->target++;
            jb->calm_since_us = now;
            break;
        }
        jb_slot_t *sl = &jb->slot[jb->next % JB_SLOTS];
        if (sl->full && sl->seq == jb->next) {
            for (int i = 0; i < SAMPLES_8K; i++) jb->last[i] = ulaw_decode(sl->ulaw[i]);
            sl->full = false;
            jb_play8k(r, line, jb->last, out);
        } else {
            jb_conceal(r, line, jb, out);       /* lost (or later than the ones after it) */
        }
        jb->next++;
    }
    if (now - jb->calm_since_us > JB_CALM_US) {
        jb->calm_since_us = now;
        if (jb->target > JB_MIN_TARGET) jb->target--;
        if (jb_depth(jb) > jb->target + 2) {    /* more queued than needed: give 20 ms back */
            jb->slot[jb->next % JB_SLOTS].full = false;
            jb->next++;
            r->st.jb_skipped++;
        }
    }
    r->st.jb_target_ms = (uint16_t)(jb->target * PTIME_MS);
}

/* Set at the end of a call that had the jitter buffer off and kept breaking
 * up (rtp_stop()); the web UI shows a banner suggesting it. */
#define JB_HINT_OFF_KEY "jitbuf_nohint"
static volatile bool s_jb_suggest;

bool rtp_jitter_buffer_get(void) { return board_feature_get(JB_KEY) == 1; }

esp_err_t rtp_jitter_buffer_set(bool on)
{
    if (on) s_jb_suggest = false;
    return board_feature_set(JB_KEY, on);
}

bool rtp_jitter_buffer_suggested(void) { return s_jb_suggest; }

void rtp_jitter_buffer_hint_dismiss(void)
{
    s_jb_suggest = false;
    board_feature_set(JB_HINT_OFF_KEY, true);
}

static int wifi_rssi_now(void)
{
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

void rtp_stats_get(int line, rtp_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    rtp_line_t *r = &s_rtp[line];
    *out = r->st;
    out->active = r->active;
    if (r->active) {
        out->duration_s = (uint32_t)((esp_timer_get_time() - r->start_us) / 1000000);
        out->rssi_end = wifi_rssi_now();
        out->heap_min_free = esp_get_minimum_free_heap_size();
    }
}

uint16_t rtp_local_port(int line)
{
    return (uint16_t)(4000 + line * 2); /* line0 -> 4000, line1 -> 4002 */
}

/* Pull exactly SAMPLES_48K uplink samples (looping short reads); pad with
 * silence on underrun so RTP cadence stays steady. */
static void read_uplink_48k(int line, int16_t *buf)
{
    size_t got = 0;
    int64_t deadline_ticks = xTaskGetTickCount() + pdMS_TO_TICKS(PTIME_MS + 10);
    while (got < SAMPLES_48K) {
        size_t n = audio_rx_read(line, buf + got, SAMPLES_48K - got, PTIME_MS);
        got += n;
        if (n == 0 && xTaskGetTickCount() >= deadline_ticks) break;
    }
    for (size_t i = got; i < SAMPLES_48K; i++) buf[i] = 0; /* pad underrun */
    if (got < SAMPLES_48K) s_rtp[line].st.tx_underruns++;
}

/* Wall-clock time as NTP (seconds since 1900, 2^-32 fractions). Only
 * differences matter to the far end, so a clock not yet set is fine. */
static void ntp_now(uint32_t *sec, uint32_t *frac)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    *sec = (uint32_t)tv.tv_sec + 2208988800u;
    *frac = (uint32_t)(((uint64_t)tv.tv_usec << 32) / 1000000);
}

/* Our report: SR if we sent media since the last one, else RR; a report
 * block on what we receive; BYE as the call ends. */
static void rtcp_send(rtp_line_t *r, bool bye)
{
    if (r->rtcp_sock < 0) return;
    uint32_t sec, frac;
    ntp_now(&sec, &frac);
    uint32_t dlsr = 0;
    if (r->peer_lsr) dlsr = (uint32_t)(((esp_timer_get_time() - r->peer_lsr_us) * 65536) / 1000000);
    rtcp_rb_t rb;
    bool have_rb = rtcp_rb_from_seq(&r->sq, r->st.jitter_us / 125, r->peer_lsr, dlsr, &rb);
    bool sender = r->st.tx_pkts != r->tx_pkts_at_report;
    r->tx_pkts_at_report = r->st.tx_pkts;
    char cname[16];
    snprintf(cname, sizeof(cname), "rp-%08lx", (unsigned long)r->ssrc);
    uint8_t pkt[96];
    size_t n = rtcp_build(pkt, sizeof(pkt), r->ssrc, sender, sec, frac, r->ts, r->st.tx_pkts, r->tx_octets,
                          have_rb ? &rb : NULL, cname, bye);
    if (n) sendto(r->rtcp_sock, pkt, n, 0, (struct sockaddr *)&r->rtcp_remote, sizeof(r->rtcp_remote));
}

/* The far end's reports: its SR times our DLSR; its report block on our
 * stream is how the call sounds at its end, and gives the round trip. */
static void rtcp_poll(rtp_line_t *r)
{
    if (r->rtcp_sock < 0) return;
    uint8_t pkt[256];
    for (int k = 0; k < 4; k++) {
        struct sockaddr_in src;
        socklen_t sl = sizeof(src);
        int n = recvfrom(r->rtcp_sock, pkt, sizeof(pkt), MSG_DONTWAIT, (struct sockaddr *)&src, &sl);
        if (n <= 0) return;
        if (src.sin_addr.s_addr != r->rtcp_remote.sin_addr.s_addr) continue;
        rtcp_info_t in;
        if (!rtcp_parse(pkt, (size_t)n, r->ssrc, &in)) continue;
        r->st.rtcp_rx++;
        if (in.sr) {
            r->peer_lsr = in.sr_ntp_mid;
            r->peer_lsr_us = esp_timer_get_time();
        }
        if (in.rb) {
            r->st.far_fraction = in.about_us.fraction;
            r->st.far_lost = in.about_us.lost;
            r->st.far_jitter_us = in.about_us.jitter * 125;
            if (in.about_us.lsr) {
                uint32_t sec, frac;
                ntp_now(&sec, &frac);
                uint32_t a = (sec << 16) | (frac >> 16);
                uint32_t rtt = a - in.about_us.lsr - in.about_us.dlsr;   /* 1/65536 s */
                if (rtt < 10u * 65536) r->st.rtt_ms = (int32_t)(((uint64_t)rtt * 1000) >> 16);
            }
        }
    }
}

static void tx_task(void *arg)
{
    int line = (int)(intptr_t)arg;
    rtp_line_t *r = &s_rtp[line];
    int16_t *in = malloc(SAMPLES_48K * sizeof(int16_t));
    uint8_t *pkt = malloc(RTP_HDR_LEN + SAMPLES_8K);
    int16_t *aec8 = malloc(SAMPLES_8K * sizeof(int16_t));
    uint8_t evpkt[RTP_EVENT_PKT_LEN];
    if (!in || !pkt || !aec8) { ESP_LOGE(TAG, "line %d tx alloc failed", line); goto out; }

    TickType_t next = xTaskGetTickCount();
    /* RTCP every 5 s on average, randomised (RFC 3550 6.2); the first sooner. */
    int rtcp_wait = 125;

    while (r->active) {
        rtcp_poll(r);
        if (--rtcp_wait <= 0) {
            rtcp_send(r, false);
            rtcp_wait = 125 + (int)(esp_random() % 250);
        }
        uint8_t *payload = pkt + RTP_HDR_LEN;
        size_t on = 0;

        if (aec_is_enabled(line)) {
            /* Echo canceller active: audio.c has already cancelled AND
             * decimated to 8 kHz (it is the only place where the played frame
             * and the captured frame are aligned -- see audio.h). Draining the
             * 48 kHz path too would steal the recorder's/diag tap's samples,
             * so this branch reads only the cancelled stream. */
            size_t got = 0;
            int64_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(PTIME_MS + 10);
            while (got < SAMPLES_8K) {
                size_t n = audio_aec_read(line, aec8 + got, SAMPLES_8K - got, PTIME_MS);
                got += n;
                if (n == 0 && xTaskGetTickCount() >= deadline) break;
            }
            if (got < SAMPLES_8K) r->st.tx_underruns++;
            for (size_t i = got; i < SAMPLES_8K; i++) aec8[i] = 0; /* pad underrun */
            for (; on < SAMPLES_8K; on++) payload[on] = ulaw_encode(aec8[on]);
        } else {
            read_uplink_48k(line, in);
            /* decimate 48k -> 8k by averaging groups of 6 (carried across packets) */
            for (size_t i = 0; i < SAMPLES_48K && on < SAMPLES_8K; i++) {
                r->dn_acc += in[i];
                if (++r->dn_n == DECIM) {
                    payload[on++] = ulaw_encode((int16_t)(r->dn_acc / DECIM));
                    r->dn_acc = 0;
                    r->dn_n = 0;
                }
            }
            while (on < SAMPLES_8K) payload[on++] = ulaw_encode(0);
        }

        /* A dialed digit (rtp_send_event()) replaces this tick's audio packet
         * with an RFC 4733 event packet, or (in-band) its audio with the tone.
         * Both share this stream's SSRC, sequence counter and clock. */
        bool is_event = event_tick(r, payload, evpkt);
        const uint8_t *out = pkt;
        size_t out_len = RTP_HDR_LEN + SAMPLES_8K;
        if (is_event) {
            out = evpkt;
            out_len = RTP_EVENT_PKT_LEN;
        } else {
            /* RTP header (RFC 3550): V=2, PT=0 (PCMU) */
            pkt[0] = 0x80;
            pkt[1] = RTP_PT_PCMU;              /* M=0 */
            pkt[2] = r->seq >> 8; pkt[3] = r->seq & 0xFF;
            pkt[4] = r->ts >> 24; pkt[5] = r->ts >> 16; pkt[6] = r->ts >> 8; pkt[7] = r->ts;
            pkt[8] = r->ssrc >> 24; pkt[9] = r->ssrc >> 16; pkt[10] = r->ssrc >> 8; pkt[11] = r->ssrc;
        }
        r->seq++;
        r->ts += SAMPLES_8K;   /* every tick, event or not, so audio resumes on time */

        /* On hold the sequence and clock still advance, as RFC 3550 expects
         * of a paused sender. */
        if (!r->send_on) {
            /* nothing sent */
        } else if (sendto(r->sock, out, out_len, 0,
                   (struct sockaddr *)&r->remote, sizeof(r->remote)) < 0) {
            r->st.tx_send_fail++;
#if RTP_SEND_DIAG
            int e = errno;
            if (e == ENOMEM) r->sf_nomem++;
            else if (e == EAGAIN || e == EWOULDBLOCK) r->sf_again++;
            else { r->sf_other++; r->sf_other_errno = e; }
            if (++r->sf_run > r->sf_longest_run) r->sf_longest_run = r->sf_run;
            if (r->sf_logged < 8) {         /* the first few in each call, in full */
                r->sf_logged++;
                ESP_LOGW(TAG, "line %d: send failed: errno %d (%s), %u in a row, free heap %u "
                         "(largest block %u), Wi-Fi %d dBm", line, e, strerror(e), r->sf_run,
                         (unsigned)esp_get_free_heap_size(),
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), wifi_rssi_now());
            }
#endif
        } else {
            r->st.tx_pkts++;
#if RTP_SEND_DIAG
            r->sf_run = 0;
#endif
            r->tx_octets += (uint32_t)(out_len - RTP_HDR_LEN);
        }

        vTaskDelayUntil(&next, pdMS_TO_TICKS(PTIME_MS));
    }
out:
    free(in);
    free(pkt);
    free(aec8);
    r->tx_task = NULL;
    vTaskDelete(NULL);
}

static void rx_task(void *arg)
{
    int line = (int)(intptr_t)arg;
    rtp_line_t *r = &s_rtp[line];
    jitbuf_t *jb = NULL;
    uint8_t *buf = malloc(RTP_HDR_LEN + 512);
    int16_t *out = malloc(SAMPLES_48K * sizeof(int16_t));
    if (!buf || !out) { ESP_LOGE(TAG, "line %d rx alloc failed", line); goto out; }

    if (r->st.jb_on) {
        jb = calloc(1, sizeof(*jb));
        if (jb) {
            jb->target = JB_MIN_TARGET;
            jb->calm_since_us = esp_timer_get_time();
            r->st.jb_target_ms = JB_MIN_TARGET * PTIME_MS;
            /* Wake at least every 10 ms, so the earpiece is fed through a gap. */
            struct timeval tv = { .tv_sec = 0, .tv_usec = 10000 };
            setsockopt(r->sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        } else {
            ESP_LOGW(TAG, "line %d: no memory for the jitter buffer, playing packets as they come", line);
            r->st.jb_on = false;
        }
    }

    int64_t  last_arr_us = 0;
    int64_t  prev_transit = 0;
    bool     have_transit = false;
    int32_t  jit16 = 0;                 /* RFC 3550 jitter, in 1/16 of a microsecond */
    /* The source we take media from (symmetric RTP: usually the SDP's
     * address, but a NAT may change the port). */
    struct sockaddr_in latched = {0};
    bool     have_latch = false;
    int64_t  latched_us = 0;            /* when it last sent us anything */
    uint32_t gen = r->remote_gen;

    while (r->active) {
        struct sockaddr_in src;
        socklen_t sl = sizeof(src);
        int n = recvfrom(r->sock, buf, RTP_HDR_LEN + 512, 0, (struct sockaddr *)&src, &sl);
        if (n < RTP_HDR_LEN + 1) {           /* timeout or runt */
            if (jb && !audio_uplink_inject_get(line)) jb_service(r, line, jb, out);
            continue;
        }
        if (buf[1] >= 192 && buf[1] <= 223) continue;   /* RTCP sent to the RTP port (RFC 5761) */
        int64_t now = esp_timer_get_time();

        /* Source: packets from the SDP's address are always taken; another
         * source only when nothing has come from ours for a second (the far
         * end moved, or a NAT changed the port). Anyone else on the network
         * can't play audio into the call. */
        if (gen != r->remote_gen) { gen = r->remote_gen; have_latch = false; }
        bool from_sdp = src.sin_addr.s_addr == r->remote.sin_addr.s_addr && src.sin_port == r->remote.sin_port;
        bool from_latch = have_latch && src.sin_addr.s_addr == latched.sin_addr.s_addr &&
                          src.sin_port == latched.sin_port;
        if (!from_latch) {
            if (!from_sdp && have_latch && now - latched_us < 1000000) { r->st.rx_stray++; continue; }
            if (have_latch || !from_sdp)
                ESP_LOGI(TAG, "line %d: taking media from %s:%u", line, inet_ntoa(src.sin_addr),
                         ntohs(src.sin_port));
            latched = src;
            have_latch = true;
        }
        latched_us = now;

        rtp_hdr_t h;
        if (!rtp_parse(buf, (size_t)n, &h)) continue;
        if (!r->recv_on) continue;          /* on hold: we asked for nothing */

        /* Counters: sequence gaps, reordering, inter-arrival gap, jitter. */
        uint32_t lost = 0;
        rtp_seq_t sv = rtp_seq_check(&r->sq, h.ssrc, h.seq, &lost);
        r->st.rx_pkts++;
        if (sv == RTP_SEQ_LATE) {
            /* Already played past it: playing it now would only garble the
             * audio. The gap it left was counted as lost; it wasn't. */
            r->st.rx_late++;
            if (r->st.rx_lost) r->st.rx_lost--;
            continue;
        }
        if (sv == RTP_SEQ_NEW_SOURCE || sv == RTP_SEQ_RESYNC) {
            /* A new stream (transfer, re-INVITE, restart): its clock and
             * numbers have nothing to do with the old one's. */
            have_transit = false;
            ESP_LOGI(TAG, "line %d: new RTP stream (%s)", line,
                     sv == RTP_SEQ_NEW_SOURCE ? "SSRC changed" : "sequence jumped");
        }
        r->st.rx_lost += lost;
        if (sv == RTP_SEQ_OK) {
            uint32_t gap_ms = (uint32_t)((now - last_arr_us) / 1000);
            if (gap_ms > r->st.rx_max_gap_ms) r->st.rx_max_gap_ms = gap_ms;
            if (gap_ms > 60) r->st.rx_gaps60++;
        }
        last_arr_us = now;
        int64_t transit = now - (int64_t)h.ts * 125;   /* 8 kHz ticks -> microseconds */
        if (have_transit) {
            int64_t dd = transit - prev_transit;
            if (dd < 0) dd = -dd;
            jit16 += (int32_t)(dd - (jit16 >> 4));
            r->st.jitter_us = (uint32_t)(jit16 >> 4);
        }
        prev_transit = transit;
        have_transit = true;

        if (h.pt != RTP_PT_PCMU || !h.payload_len) continue; /* only PCMU */

        const uint8_t *pl = buf + h.payload;
        int npl = (int)h.payload_len;

        /* Answering machine (uplink inject): the caller's audio goes to the
         * recorder, not the earpiece queue, so pace nothing: play it straight. */
        if (jb && npl == SAMPLES_8K && !audio_uplink_inject_get(line)) {
            jb_put(r, jb, h.seq, pl);
            jb_service(r, line, jb, out);
            continue;
        }

        /* µ-law -> 8k PCM -> linear-interp upsample x6 -> 48k */
        size_t oo = 0;
        for (int i = 0; i < npl && oo + DECIM <= SAMPLES_48K; i++) {
            int16_t cur = ulaw_decode(pl[i]);
            if (!r->up_primed) { r->up_prev = cur; r->up_primed = true; }
            for (int k = 0; k < DECIM; k++) {
                int32_t v = r->up_prev + (int32_t)(cur - r->up_prev) * k / DECIM;
                out[oo++] = (int16_t)v;
            }
            r->up_prev = cur;
        }
        if (oo && audio_ext_write_downlink(line, out, oo) < oo) r->st.dl_drops++;
    }
out:
    free(jb);
    free(buf);
    free(out);
    r->rx_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t rtp_start(int line, const char *remote_ip, uint16_t remote_port)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return ESP_ERR_INVALID_ARG;
    rtp_line_t *r = &s_rtp[line];
    if (r->active) rtp_stop(line);

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return ESP_FAIL;

    struct sockaddr_in local = {
        .sin_family = AF_INET,
        .sin_port = htons(rtp_local_port(line)),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&local, sizeof(local)) < 0) {
        ESP_LOGE(TAG, "line %d: bind RTP :%u failed", line, rtp_local_port(line));
        close(sock);
        return ESP_FAIL;
    }
    /* recv timeout so rx_task can notice r->active going false */
    struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    memset(&r->remote, 0, sizeof(r->remote));
    r->remote.sin_family = AF_INET;
    r->remote.sin_port = htons(remote_port);
    r->remote.sin_addr.s_addr = inet_addr(remote_ip);

    r->sock = sock;
    r->send_on = r->recv_on = true;
    /* RTCP: the next port up. A call works without it. */
    r->rtcp_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (r->rtcp_sock >= 0) {
        struct sockaddr_in lc = local;
        lc.sin_port = htons(rtp_local_port(line) + 1);
        if (bind(r->rtcp_sock, (struct sockaddr *)&lc, sizeof(lc)) < 0) {
            ESP_LOGW(TAG, "line %d: bind RTCP :%u failed -- no RTCP this call", line, rtp_local_port(line) + 1);
            close(r->rtcp_sock);
            r->rtcp_sock = -1;
        }
    }
    r->rtcp_remote = r->remote;
    r->rtcp_remote.sin_port = htons(remote_port + 1);
    memset(&r->sq, 0, sizeof(r->sq));
    r->tx_octets = 0;
    r->tx_pkts_at_report = 0;
    r->peer_lsr = 0;
    r->remote_gen++;
    r->local_port = rtp_local_port(line);
    r->seq = (uint16_t)esp_random();
    r->ts = esp_random();
    r->ssrc = esp_random();
    r->dn_acc = 0; r->dn_n = 0;
    r->up_prev = 0; r->up_primed = false;
    if (!r->evq) r->evq = xQueueCreate(EV_QUEUE_LEN, sizeof(uint8_t));
    else xQueueReset(r->evq);
    r->ev_phase = EV_IDLE;
    memset(&r->st, 0, sizeof(r->st));
    r->st.jb_on = rtp_jitter_buffer_get();
#if RTP_SEND_DIAG
    r->sf_nomem = r->sf_again = r->sf_other = r->sf_logged = 0;
    r->sf_other_errno = 0;
    r->sf_run = r->sf_longest_run = 0;
#endif
    r->st.rtt_ms = -1;
    r->start_us = esp_timer_get_time();
    r->st.rssi_start = wifi_rssi_now();
    r->active = true;

    /* Priority 6: above the web server, the phone logic and SIP (all 5), so
     * a big page, a download or a firmware upload can't hold up a call's
     * 20 ms packets. Both tasks are short and mostly blocked (recv timeout,
     * tx pacing), so they don't starve those either. */
    r->rx_task = r->tx_task = NULL;
    TaskHandle_t rx = NULL, tx = NULL;
    BaseType_t ok = xTaskCreate(rx_task, "rtp_rx", 4096, (void *)(intptr_t)line,
                                tskIDLE_PRIORITY + 6, &rx);
    if (ok == pdPASS) r->rx_task = rx;
    if (ok == pdPASS) {
        ok = xTaskCreate(tx_task, "rtp_tx", 4096, (void *)(intptr_t)line, tskIDLE_PRIORITY + 6, &tx);
        if (ok == pdPASS) r->tx_task = tx;
    }
    if (ok != pdPASS) {
        /* Without both tasks the call would connect with one-way or no
         * audio. Fail instead: both callers send BYE and close the call. */
        ESP_LOGE(TAG, "line %d: no memory for the RTP tasks -- not connecting the call", line);
        rtp_stop(line);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "line %d: RTP up, local :%u <-> %s:%u",
             line, r->local_port, remote_ip, remote_port);
    return ESP_OK;
}

void rtp_stop(int line)
{
    if (line < 0 || line >= AUDIO_NUM_LINES) return;
    rtp_line_t *r = &s_rtp[line];
    if (!r->active) return;
    r->active = false;
    /* Let tasks observe the flag and exit (rx wakes on its 200 ms timeout). */
    for (int i = 0; i < 20 && (r->tx_task || r->rx_task); i++) vTaskDelay(pdMS_TO_TICKS(20));
    if (r->sock >= 0) { close(r->sock); r->sock = -1; }
    if (r->rtcp_sock >= 0) {
        rtcp_send(r, true);   /* BYE: we're leaving the session */
        close(r->rtcp_sock);
        r->rtcp_sock = -1;
    }
    r->st.duration_s = (uint32_t)((esp_timer_get_time() - r->start_us) / 1000000);
    r->st.rssi_end = wifi_rssi_now();
    r->st.heap_min_free = esp_get_minimum_free_heap_size();
    {
        const rtp_stats_t *t = &r->st;
        uint32_t expected = t->rx_pkts + t->rx_lost;
        ESP_LOGI(TAG, "line %d: RTP stopped after %lu s -- rx %lu pkts, lost %lu (%lu.%lu%%), late %lu, "
                 "jitter %lu.%lu ms, max gap %lu ms (%lu over 60), playback drops %lu, stray %lu; "
                 "tx %lu pkts, mic underruns %lu, send fails %lu; Wi-Fi %d -> %d dBm, min free heap %lu",
                 line, (unsigned long)t->duration_s, (unsigned long)t->rx_pkts, (unsigned long)t->rx_lost,
                 (unsigned long)(expected ? t->rx_lost * 100 / expected : 0),
                 (unsigned long)(expected ? (t->rx_lost * 1000 / expected) % 10 : 0),
                 (unsigned long)t->rx_late, (unsigned long)(t->jitter_us / 1000),
                 (unsigned long)((t->jitter_us % 1000) / 100), (unsigned long)t->rx_max_gap_ms,
                 (unsigned long)t->rx_gaps60, (unsigned long)t->dl_drops, (unsigned long)t->rx_stray,
                 (unsigned long)t->tx_pkts,
                 (unsigned long)t->tx_underruns, (unsigned long)t->tx_send_fail,
                 t->rssi_start, t->rssi_end, (unsigned long)t->heap_min_free);
        /* At least 10 s long, and a gap over 60 ms every 5 s or more often:
         * that's audible skipping, which the jitter buffer smooths out. */
        if (!t->jb_on && t->duration_s >= 10 && t->rx_gaps60 >= 5 &&
            t->rx_gaps60 * 5 >= t->duration_s && board_feature_get(JB_HINT_OFF_KEY) != 1) {
            s_jb_suggest = true;
            ESP_LOGW(TAG, "line %d: %lu gaps over 60 ms in %lu s: suggesting the jitter buffer",
                     line, (unsigned long)t->rx_gaps60, (unsigned long)t->duration_s);
        }
#if RTP_SEND_DIAG
        if (t->tx_send_fail)
            ESP_LOGW(TAG, "line %d: send failures: %u out of memory (ENOMEM), %u queue full (EAGAIN), "
                     "%u other (last errno %d); longest run %u packets", line, r->sf_nomem,
                     r->sf_again, r->sf_other, r->sf_other_errno, r->sf_longest_run);
#endif
        if (t->jb_on)
            ESP_LOGI(TAG, "line %d: jitter buffer: %lu packets concealed, ran dry %lu times, "
                     "%lu skipped, ended at %u ms", line, (unsigned long)t->jb_concealed,
                     (unsigned long)t->jb_rebuffers, (unsigned long)t->jb_skipped, t->jb_target_ms);
        if (t->rtcp_rx)
            ESP_LOGI(TAG, "line %d: the far end heard: lost %ld (%u%% lately), jitter %lu.%lu ms, round trip %s%ld ms",
                     line, (long)t->far_lost, (unsigned)(t->far_fraction * 100 / 256),
                     (unsigned long)(t->far_jitter_us / 1000), (unsigned long)((t->far_jitter_us % 1000) / 100),
                     t->rtt_ms < 0 ? "unknown " : "", (long)(t->rtt_ms < 0 ? 0 : t->rtt_ms));
        else
            ESP_LOGI(TAG, "line %d: no RTCP from the far end", line);
    }
}
