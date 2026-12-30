#include "weather.h"
#include "timeclock.h"
#include "localcall.h"
#include "phrases.h"
#include "hunt.h"
#include "wifi.h"
#include "telephony.h"
#include "dialplan.h"
#include "ag1170.h"
#include "board_pins.h"   /* BOARD_NUM_LINES */
#include "audio.h"
#include "dtmf.h"
#include "dtmf_test.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "board_config.h"
#include "tones.h"
#include "voip.h"
#include "pt_escape.h"
#include "homecall.h"
#include "player.h"
#include "recorder.h"
#include "storage.h"
#include "activity.h"
#include "webhook.h"
#include "callcap.h"
#include "bt_companion.h"
#include "auxpins.h"
#include "payphone.h"
#include "coin_tone.h"
#include "coin_bell.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "board.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <time.h>

static const char *TAG = "telephony";

/* SNTP (see wifi.c) sets the system clock without a TZ, so this is UTC.
 * Before it syncs, time() reads from the 1970 epoch -- anything before
 * ~2024 is obviously unsynced, so fall back to a boot-relative tag rather
 * than naming every early recording "19700101_000003.wav" and colliding.
 *
 * No line number in the name (dropped 2026-09-14 -- the old "rec_l<N>_..."
 * form reads as the digits "10" at a glance, not "line 0", and confused
 * more than it disambiguated). Two lines finishing a 211 in the exact same
 * second would collide and one recording would overwrite the other, but
 * that's a same-second coincidence across two separate handsets, not a
 * real-world scenario worth the readability cost of keeping the line
 * number in every filename. */
static void rec_name_timestamped(char *out, size_t out_len)
{
    time_t now = time(NULL);
    if (now < 1700000000) {
        snprintf(out, out_len, "rec_boot%lld.wav",
                 (long long)(esp_timer_get_time() / 1000));
        return;
    }
    struct tm t;
    localtime_r(&now, &t);   /* local wall clock -- see the note on naming below */
    snprintf(out, out_len, "rec_%04d%02d%02d_%02d%02d%02d.wav",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
             t.tm_hour, t.tm_min, t.tm_sec);
}

/* Array width stays 2 to match the codec's stereo L/R pair (AUDIO_NUM_LINES),
 * so per-line state is never indexed out of bounds. But only BOARD_NUM_LINES
 * lines are actually *serviced* -- on a 1-line board, line 1 has no SLIC, so
 * feeding it hook/ring/VoIP events would leave a phantom line stuck (e.g. an
 * inbound VoIP call to the 2nd extension "ringing" a handset that isn't
 * there). Events for lines >= BOARD_NUM_LINES are dropped, and the periodic
 * FSM servicing/taps only run for real lines. */
#define NLINES        2
#define NLINES_ACTIVE BOARD_NUM_LINES
#define PEER_NONE     (-1)
#define PEER_VOIP     (-2)
#define PEER_BT       (-3) /* the Bluetooth-paired phone's call, via bt_companion */

/* What an in-progress TEL_PLAYING_RECORD_PROMPT/TEL_RECORD_BEEP/TEL_RECORDING
 * sequence is actually for -- all three purposes share the exact same state
 * shape (play something, beep, record), but differ in which file plays,
 * which audio source is captured, what filename the result gets, and how
 * finishing is handled. See start_recording_archive/_greeting/_voicemail()
 * and the IN_CLIP_DONE/tone_return_us/IN_REC_DONE dispatches below. */
typedef enum {
    REC_NONE = 0,
    REC_ARCHIVE,   /* 211: leave a message, self-recorded */
    REC_GREETING,  /* 899: record this line's answering-machine greeting */
    REC_VOICEMAIL, /* answering machine capturing a caller's message */
} rec_purpose_t;

/* internal event queue (decouples ISR/other-task callbacks from the FSM) */
typedef enum {
    IN_OFFHOOK = 0, IN_ONHOOK, IN_DIGIT,
    IN_VOIP_INCOMING, IN_VOIP_ANSWERED, IN_VOIP_CLOSED, IN_VOIP_RINGING, IN_VOIP_EARLY,
    IN_CLIP_DONE,
    IN_REC_DONE,
    IN_BT_CALL,   /* .digit carries the new bt_call_state_t */
    IN_COIN,      /* .digit = cents (negative: unrecognized tones, minus the beeps; 0: a bell ring that wasn't a coin),
                   * .kind = payphone_src_t */
} in_type_t;

typedef struct {
    int       line;
    in_type_t type;
    char      digit;
    uint8_t   kind;     /* IN_REC_DONE: the rec_purpose_t it was started for */
} in_evt_t;

#define COIN_Q_MAX 4   /* coins whose clips wait behind the one playing */
/* SIP pass-through: digits dialed before the server's dial-tone call answers
 * wait here. 8 covers a 7-digit number plus one. */
#define PT_BUF_MAX 8
typedef struct {
    tel_state_t          state;
    dialplan_collector_t coll;
    bool                 bt_music_pass; /* in BT_PASSTHROUGH only because the paired phone is playing music */
    int64_t              bt_music_seen_us; /* last time that music was seen playing */
    bool                 dialing;
    int64_t              last_digit_us;
    int                  peer;          /* local peer line, PEER_VOIP, or PEER_NONE */
    voice_effect_t       call_fx;
    dtmf_detector_t      det;
    char                 last_number[24];
    /* Caller ID of the most recent inbound VoIP call (kept after the call
     * ends so the web UI can show who last called). caller_name is "" when
     * the caller sent no display name. */
    char                 caller_name[40];
    char                 caller_number[32];
    char                 last_dtmf_digit;   /* for tonemon/bringup introspection */
    int64_t              last_dtmf_us;
    /* Recent mic (uplink) and earpiece (downlink) levels, peak-held with a
     * ~50 ms decay, for telling this phone's own key press from a far-end
     * tone leaking back into the mic (see dtmf_tap()). */
    uint16_t             mic_hold, ear_hold;
    /* What the mic side heard on dial tone this pickup, logged at a hang-up with nothing dialed
     * (key_check_log()): tells a line the board can't hear from keys it hears but doesn't recognize. */
    int64_t              kc_since_us;    /* first dial tone of this pickup, 0 = none yet */
    uint32_t             kc_n, kc_sum;   /* audio frames measured, and the sum of their levels */
    uint16_t             kc_min, kc_max, kc_other;   /* kc_other: the codec's other channel, at most */
    uint8_t              kc_keys;        /* keys recognized */
    bool                 kc_dialed;      /* one of them was dialed */
    int64_t              wx_until_us;    /* 1212 is waiting for the forecast, at most until then; 0 = not */
    /* transient tone auto-return */
    int64_t              tone_return_us; /* 0 = no auto-return */
    bool                 dialout_tone;   /* the second dial tone (after the dial-out 9) is playing */
    tel_state_t          tone_return_state;
    uint8_t              wrong_msg;      /* wrong number: 1 = intercept tone, then the message; 2 = message playing */
    /* off-hook alert: when the current dial-tone dwell expires (0 = not
     * armed, i.e. not sitting on dial tone or the feature is disabled) */
    int64_t              offhook_alert_at_us;
    /* intercom: when dial tone has gone unused long enough to ring the other line (0 = not armed) */
    int64_t              intercom_at_us;
    /* Reading a string of digits aloud (dial 314, pi): the string, how far
     * through it we are, when to start the next clip, and whether one is
     * playing right now. NULL = not reading. */
    const char          *seq;
    uint16_t             seq_i;
    int64_t              seq_next_us;
    bool                 seq_playing;
    /* Timer (dial 852). timer_digits/timer_n: the minutes being entered;
     * timer_wait_until_us: give up waiting for a first digit at this time.
     * timer_end_us: when the running timer goes off (0 = none); it rings
     * timer_rounds more times, timer_next_us apart. Kept in RAM only. */
    char                 timer_digits[5];
    uint8_t              timer_n;
    int64_t              timer_wait_until_us;
    int64_t              timer_end_us;
    int64_t              timer_next_us;
    uint8_t              timer_rounds;
    bool                 timer_ringing;    /* timer_end_us has passed and the bell rounds are running */
    bool                 timer_announce;   /* play TIMER_DONE_NAME once the line is on dial tone */
    int                  timer_minutes;    /* minutes accepted, counting down from the hang-up */
    bool                 timer_accepted;   /* the minutes are in; waiting to hang up on the caller */
    /* Messages (dial 674): msg_cur is the voicemail file being played or just played. */
    bool                 msg_active;
    uint8_t              msg_stage;        /* MSG_STAGE_* */
    char                 msg_cur[STORAGE_MAX_NAME];
    int64_t              timer_hangup_us;  /* when the line hangs up on the caller */
    /* Alarm (dial 256): entry reuses the timer's digit collection (entry_alarm
     * says which one is being asked). alarm_at is when it rings (wall clock,
     * kept in flash); it then rings alarm_rounds more times. */
    bool                 entry_alarm;
    time_t               alarm_at;
    bool                 alarm_ringing;
    uint8_t              alarm_rounds;
    int64_t              alarm_next_us;
    bool                 alarm_announce;   /* play ALARM_DONE_NAME once the line is on dial tone */
    /* A spoken readback digit was started (it ends by itself and then
     * silences the line, so anything that sets new audio stops it first). */
    bool                 rb_clip;
    /* active recording (211 archive, 212 greeting, or answering-machine
     * voicemail -- see rec_purpose_t) */
    char                 rec_name[STORAGE_MAX_NAME];
    rec_purpose_t        rec_purpose;
    /* Set right before recorder_stop()/player_stop() when a real off-hook
     * on the OTHER (called) line interrupts an in-progress local-peer
     * voicemail -- see on_offhook()'s barge-in handling. Tells IN_REC_DONE
     * to connect the two live instead of the normal REC_VOICEMAIL cleanup. */
    bool                 am_bargein;
    /* esp_timer_get_time() when ag1170_ring_start() was last called on this
     * line (0 = not currently ringing/not tracked) -- the answering
     * machine's ring counter derives "how many rings so far" from this
     * rather than a separate per-cycle counter; see the FSM tick loop. */
    int64_t              ring_started_us;
    /* board_am_get(line) snapshotted at the same moment as ring_started_us,
     * NOT re-read every tick -- the ring-count check runs every 10ms while
     * ringing, and board_am_get() hits NVS each call; re-reading it that
     * often would be ~100 NVS opens/sec per ringing line for no benefit
     * (also means settings changed mid-ring don't retroactively change an
     * already-ringing call's behavior, which is the more sensible
     * semantic anyway). */
    board_am_cfg_t        ring_am_cfg;
    /* Payphone (payphone.h): the line's coin tone detector, the credit for
     * this pickup, and the "please deposit" message's timing in TEL_COIN_WAIT
     * (coin_next_us: play it again then; coin_alert_us: give up and sound the
     * off-hook alert then; 0 = not armed). */
    union { coin_tone_det_t tone; coin_bell_det_t bell; } coin;   /* one at a time: coin_bells says which */
    bool                 coin_bells;
    bool                 coin_on;       /* coins were being listened for (coin_listening()) */
    int64_t              coin_lift_us;  /* when the handset was last lifted */
    int64_t              coin_heard_us; /* when the coin detector last got audio */
    uint8_t              coin_ring_n;   /* windows of the last bell ring to log */
    int                  credit_cents;
    bool                 ring_pickup;      /* this pickup answered the timer/alarm bell: no coin prompt (payphone) */
    int64_t              coin_next_us;
    int64_t              coin_alert_us;
    /* The coins dropped since the handset was lifted and not yet collected
     * (the phone's hopper), whether a call this line placed was answered,
     * and the state at the last tick, to see that answer happen. */
    int                  hopper_cents;
    int                  hopper_n;     /* how many coins that is: the hopper jams if too many pile up */
    bool                 answered;
    bool                 code_used;    /* a paid board code (not a call) ran this pickup: see unanswered_collect */
    tel_state_t          tick_state;
    /* A coin's clip is playing, and the coins that came in meanwhile (their payphone_coin_index) wait
     * to be said right after it. coin_play_until_us bounds a flag left stale by a cut-off clip;
     * coin_tail_until_us is the quiet after a coin clip, where the next coin is still said at once. */
    bool                 coin_playing;
    int64_t              coin_play_until_us;
    int64_t              coin_tail_until_us;
    int8_t               coin_q[COIN_Q_MAX];
    int                  coin_q_n;
    /* A paid number dialed before the coins covered it: the coins that pay for it dial it again
     * (coin_held), after the coin's message and a moment of quiet. */
    bool                 coin_held;
    dialplan_action_t    coin_act;
    dialplan_collector_t coin_coll;
    /* Ring-back (telephony_ring_clip(): the 811 code, scavenger hunt clues):
     * rings once cbk_due_us passes with the line idle and on-hook, cbk_rounds
     * more times; whoever answers hears cbk_clip. cbk_wait_onhook: the
     * handset was up when it was asked for, so the delay starts at hang-up. */
    int64_t              cbk_due_us;
    int64_t              cbk_delay_us;
    int64_t              cbk_next_us;
    bool                 cbk_wait_onhook;
    bool                 cbk_ringing;
    bool                 cbk_announce;
    uint8_t              cbk_rounds;
    uint8_t              cbk_max_rounds;
    char                 cbk_clip[STORAGE_MAX_NAME];
    bool                 cbk_repeat;       /* the clip is a hunt clue: offer a repeat after it */
    uint8_t              cbk_step;         /* a scavenger hunt step + 1 (hunt_ring_answered() once it plays); 0 = none */
    /* A scavenger hunt clue's repeat (hunt.h): rep_stage 1 = the clue is
     * playing, 2 = it ended and the phone waits until rep_until_us for a 2
     * (which plays it again); any other digit dials as usual. */
    uint8_t              rep_stage;
    /* A scavenger hunt question (hunt.h): hq_stage 1 = it's being asked,
     * 2 = listening for the answer (hq_buf), 3 = the wrong-answer message
     * (then it's asked again), 4 = the "when right" text. hq_step = step + 1. */
    uint8_t              hq_stage, hq_step, hq_want, hq_len, hq_idle;
    uint8_t              hq_next;          /* a step + 1 that follows in this call once the clip ends; 0 = none */
    char                 hq_buf[12];
    int64_t              hq_last_us;
    char                 hq_clip[STORAGE_MAX_NAME];
    int64_t              rep_until_us;
    char                 rep_clip[STORAGE_MAX_NAME];
    bool                 wifi_setup;       /* 888 was dialled: restart into Wi-Fi setup when its message ends */
    bool                 sig_meter;        /* 744: beeping the Wi-Fi signal (TEL_PLAYING) */
    bool                 clk;              /* 6478 / 863: the speaking clock is running (TEL_PLAYING), timeclock.h */
    int64_t              clk_end_us;       /* when it gives up for the off-hook tone */
    int64_t              sig_next_us;      /* its next beep */
    int64_t              sig_end_us;       /* when it gives up and returns to dial tone */
    /* SIP pass-through (voip_pt_get()): this pickup's call is the server's
     * dial-tone call; the digits waiting for it to answer; the local codes
     * prefix matcher; reorder after that call ended, which the off-hook alert
     * follows; and the last dial-tone call's result, for the web UI. */
    bool                 pt_call;
    char                 pt_buf[PT_BUF_MAX + 1];
    uint8_t              pt_n;
    pt_escape_t          pt_esc;
    bool                 pt_reorder;
    char                 pt_status[72];
    /* Server-numbers mode (VOIP_DIAL_SERVER): this phone collects the number
     * (sip_num, the local codes prefix matched in pt_esc) and sends it; after
     * the prefix, sip_local hands the rest to the dial plan. */
    bool                 sip_collect;
    bool                 sip_local;
    char                 sip_num[24];
    uint8_t              sip_n;
    /* An outbound VoIP call's progress: silence until the far end rings
     * (local ringback) or sends early media (its own audio), with local
     * ringback anyway once voip_ringback_at_us passes, in case neither
     * comes. */
    bool                 voip_rang;
    bool                 voip_early;
    int64_t              voip_ringback_at_us;
} line_t;

static line_t        s_line[NLINES];
static QueueHandle_t s_q;

static void voip_progress_start(int line);
static const char *pt_result_text(int result, char *buf, size_t len);

/* Test-mode injection (host DVT harness). When enabled, off-hook/on-hook and
 * dialed digits can be injected via telephony_test_*(); s_test_offhook shadows
 * the real SLIC hook state so the FSM's hook-dependent branches (post-clip
 * return to dial tone vs. idle, etc.) behave exactly as with a real handset. */
static volatile bool s_test_enabled;
static bool          s_test_offhook[NLINES];

/* Effective hook state: injected shadow in test mode, else the real SLIC. */
static bool line_offhook(int line)
{
    if (s_test_enabled) return (line >= 0 && line < NLINES) ? s_test_offhook[line] : false;
    return ag1170_is_offhook(line);
}

const char *telephony_state_name(tel_state_t s)
{
    switch (s) {
        case TEL_IDLE: return "IDLE";
        case TEL_DIALTONE: return "DIALTONE";
        case TEL_DIALING: return "DIALING";
        case TEL_RINGBACK: return "RINGBACK";
        case TEL_RINGING: return "RINGING";
        case TEL_INCALL: return "INCALL";
        case TEL_BUSY: return "BUSY";
        case TEL_REORDER: return "REORDER";
        case TEL_PLAYING: return "PLAYING";
        case TEL_RECORDING: return "RECORDING";
        case TEL_OFFHOOK_ALERT: return "OFFHOOK_ALERT";
        case TEL_PLAYING_RECORD_PROMPT: return "PLAYING_RECORD_PROMPT";
        case TEL_RECORD_BEEP: return "RECORD_BEEP";
        case TEL_TIMER_ENTRY: return "TIMER_ENTRY";
        case TEL_BT_PASSTHROUGH: return "BT_PASSTHROUGH";
        case TEL_COIN_WAIT: return "COIN_WAIT";
        case TEL_PT_CONNECTING: return "PT_CONNECTING";
        default: return "?";
    }
}

tel_state_t telephony_state(int line)
{
    return (line >= 0 && line < NLINES) ? s_line[line].state : TEL_IDLE;
}
const char *telephony_last_number(int line)
{
    return (line >= 0 && line < NLINES) ? s_line[line].last_number : "";
}

const char *telephony_pt_status(int line)
{
    return (line >= 0 && line < NLINES) ? s_line[line].pt_status : "";
}

const char *telephony_caller_name(int line)
{
    return (line >= 0 && line < NLINES) ? s_line[line].caller_name : "";
}

const char *telephony_caller_number(int line)
{
    return (line >= 0 && line < NLINES) ? s_line[line].caller_number : "";
}

char telephony_last_dtmf(int line, int64_t *at_us)
{
    if (line < 0 || line >= NLINES) return 0;
    if (at_us) *at_us = s_line[line].last_dtmf_us;
    return s_line[line].last_dtmf_digit;
}

/* ---- callbacks (run in other task contexts; just enqueue) ---- */
static TaskHandle_t s_fsm_task;

/* Queues an event for the phone logic. A lost hang-up, clip end or call end
 * leaves a line stuck in a state nothing will ever move it out of, so those
 * wait a little for room (wait_ms) -- never on the phone logic's own task,
 * which is the one that empties the queue. The audio task can't wait at all
 * (0): its events are digits and coins, and a full queue is at least logged. */
static void post_event(const in_evt_t *e, uint32_t wait_ms)
{
    static uint32_t lost;
    TickType_t wait = xTaskGetCurrentTaskHandle() == s_fsm_task ? 0 : pdMS_TO_TICKS(wait_ms);
    if (xQueueSend(s_q, e, wait) == pdTRUE) return;
    if (lost++ % 32 == 0)   /* not once per digit of a burst */
        ESP_LOGE(TAG, "line %d: event %d lost -- the event queue is full (%lu so far)",
                 e->line, (int)e->type, (unsigned long)lost);
}
/* The line under the rotary dial test (telephony_pulse_test_*), -1 = none. Its
 * digits go nowhere: the test times the pulses itself. */
static volatile int s_pt_line = -1;
static pulse_test_capture_t *volatile s_pt_cap;

static void ag_cb(const ag1170_event_t *ev, void *ctx)
{
    /* Test mode: the injected hook state is the line's state, so the real handset and dial are ignored
     * (telephony_test_set_enabled() brings the lines back in step with them when it ends). */
    if (s_test_enabled) return;
    in_evt_t e = { .line = ev->line, .digit = 0 };
    switch (ev->type) {
        case AG1170_EV_OFFHOOK: e.type = IN_OFFHOOK; break;
        case AG1170_EV_ONHOOK:  e.type = IN_ONHOOK;  break;
        case AG1170_EV_DIGIT:   if (ev->line == s_pt_line) return;   /* the rotary dial test's */
                                e.type = IN_DIGIT; e.digit = (char)('0' + ev->digit); break;
        default: return;
    }
    post_event(&e, 200);
}

/* The line under the touch-tone test (telephony_dtmf_test_*), -1 = none. Its
 * digits go to the test, not the dial plan. */
static volatile int s_dt_line = -1;
static dtmf_test_capture_t *volatile s_dt_cap;

/* Coins are listened for only where one can pay for something: not during a call or a clip, where
 * the far end's voice or the clip comes back on the line and can sound like a coin. */
static bool coin_listening(int line)
{
    switch (s_line[line].state) {
        case TEL_DIALTONE:
        case TEL_DIALING:
        case TEL_COIN_WAIT:
            return true;
        case TEL_PLAYING:   /* a coin's own message: the next coin may drop during it */
            return s_line[line].coin_playing || esp_timer_get_time() < s_line[line].coin_tail_until_us;
        default:
            return false;
    }
}

static void dtmf_tap(int line, const int16_t *mono, size_t n, void *ctx)
{
    /* On-hook, the only thing on this input is SLIC/line noise -- which the
     * Goertzel detector was intermittently reading as a real '6' continuously
     * while idle (seen live: a steady stream of false START/END pairs with
     * nobody near the phone). Gating on off-hook matches every real source of
     * DTMF (a live call, or `tonemon`'s own instructions to dial while off-
     * hook) and costs nothing: bench-testing generated tones via test_loopback
     * (audio.c) still goes through this same tap when actually off-hook, and
     * `dtmf_gen`'s own test script (test_dtmf.py) never touches the detector
     * at all, just plays tones for a human to listen to.
     * The real SLIC hook counts too: in test mode line_offhook() reads only
     * the injected shadow, so a real loop (the bench's line test, which runs
     * with test mode on) would otherwise never reach the detector. */
    if (!line_offhook(line) && !ag1170_is_offhook(line)) return;
    if (payphone_tones_on_line(line)) {
        bool bells = payphone_bells();
        /* A gap longer than a dial pulse or a contact jolted by a coin: a new pickup. */
        int64_t now = esp_timer_get_time();
        bool lifted = now - s_line[line].coin_heard_us > 400000;
        s_line[line].coin_heard_us = now;
        if (lifted) s_line[line].coin_lift_us = now;
        bool on = coin_listening(line), resumed = on && !s_line[line].coin_on;
        s_line[line].coin_on = on;
        if (bells != s_line[line].coin_bells || resumed || (bells && lifted)) {   /* or the phone type was changed */
            s_line[line].coin_bells = bells;
            if (bells) {
                coin_bell_init(&s_line[line].coin.bell, audio_sample_rate());
                /* Back at dial tone, not just lifted: no handset jolt to ignore. */
                if (now - s_line[line].coin_lift_us > 1000000) s_line[line].coin.bell.hold = 0;
            } else coin_tone_init(&s_line[line].coin.tone, audio_sample_rate());
        }
        int c = !on ? 0 : bells ? coin_bell_push(&s_line[line].coin.bell, mono, n) : coin_tone_push(&s_line[line].coin.tone, mono, n);
        bool ring = on && bells && s_line[line].coin.bell.heard;
        if (ring) {
            s_line[line].coin_ring_n = s_line[line].coin.bell.heard;
            s_line[line].coin.bell.heard = 0;
        }
        if (c || ring) {   /* 0 cents: a ring that wasn't a coin, only logged */
            in_evt_t e = { .line = line, .type = IN_COIN, .digit = (char)c, .kind = bells ? PAYPHONE_SRC_BELL : PAYPHONE_SRC_TONE };
            post_event(&e, 0);
        }
    }
    uint16_t mic = audio_rx_level(line), ear = audio_tx_level(line);
    uint16_t mh = s_line[line].mic_hold, eh = s_line[line].ear_hold;
    s_line[line].mic_hold = mic > mh - mh / 8 ? mic : mh - mh / 8;
    s_line[line].ear_hold = ear > eh - eh / 8 ? ear : eh - eh / 8;
    if (s_line[line].state == TEL_DIALTONE && s_line[line].kc_since_us) {
        line_t *L = &s_line[line];
        uint16_t other = audio_rx_level(line ^ 1);
        if (!L->kc_n || mic < L->kc_min) L->kc_min = mic;
        if (mic > L->kc_max) L->kc_max = mic;
        if (other > L->kc_other) L->kc_other = other;
        if (L->kc_sum < UINT32_MAX - UINT16_MAX) { L->kc_sum += mic; L->kc_n++; }
    }
    char d = dtmf_detector_push(&s_line[line].det, mono, n);
    if (d) {
        /* Recorded for tonemon/bringup introspection regardless of key --
         * the detector runs continuously on every audio block, independent
         * of dial state, so this is a free non-invasive tap point. */
        s_line[line].last_dtmf_digit = d;
        s_line[line].last_dtmf_us = esp_timer_get_time();
    }
    if (line == s_dt_line) {
        if (d && s_dt_cap) dtmf_test_on_digit(s_dt_cap, d);
        return;
    }
    if ((d >= '0' && d <= '9') || d == '*' || d == '#') {
        /* A far-end key's tone plays in this earpiece and leaks back into
         * the mic, weaker than it was played; a key on this phone is louder
         * in the mic than whatever the earpiece is playing. .kind = 1: the
         * earpiece was louder, so it's most likely the far end's tone. */
        in_evt_t e = { .line = line, .type = IN_DIGIT, .digit = d,
                       .kind = s_line[line].ear_hold > s_line[line].mic_hold };
        post_event(&e, 0);
    }
}

/* player_play()'s done_cb -- runs on the player task, just enqueues like
 * every other input source (ag_cb/dtmf_tap/voip_cb) so the FSM only ever
 * changes state from its own task. */
static void clip_done_cb(int line, void *ctx)
{
    in_evt_t e = { .line = line, .type = IN_CLIP_DONE, .digit = 0 };
    post_event(&e, 200);
}

static void note_new_message(void);   /* message waiting, below */

/* recorder_start()'s done_cb -- same pattern: enqueue so the FSM decides what
 * happens next (back to dial tone, or idle if the caller already hung up). */
static void rec_done_cb(int line, bool ok, void *ctx)
{
    /* ctx carries the purpose the recording was started for: end_call()
     * clears rec_purpose before this event arrives (a caller hanging up on
     * the answering machine), so it can't be read back from the line. */
    in_evt_t e = { .line = line, .type = IN_REC_DONE, .digit = ok ? 1 : 0,
                   .kind = (uint8_t)(intptr_t)ctx };
    post_event(&e, 200);
}

static void voip_cb(const voip_event_t *ev, void *ctx)
{
    in_evt_t e = { .line = ev->line, .digit = 0 };
    switch (ev->type) {
        case VOIP_EV_INCOMING:    e.type = IN_VOIP_INCOMING; break;
        case VOIP_EV_ANSWERED:    e.type = IN_VOIP_ANSWERED; break;
        case VOIP_EV_CLOSED:      e.type = IN_VOIP_CLOSED;   break;
        case VOIP_EV_RINGING:     e.type = IN_VOIP_RINGING;  break;
        case VOIP_EV_EARLY_MEDIA: e.type = IN_VOIP_EARLY;    break;
        default: return; /* registration events: ignore for FSM */
    }
    post_event(&e, 200);
}

/* Runs in bt_companion's task -- just queue it, like every other source. */
static void bt_call_cb(bt_call_state_t state, void *ctx)
{
    (void)ctx;
    in_evt_t e = { .line = 0, .type = IN_BT_CALL, .digit = (char)state };
    post_event(&e, 200);
}

/* ---- state helpers ---- */
#define KEY_CHECK_MIN_US (2 * 1000000LL)   /* a shorter listen to the dial tone says nothing */

static void key_check_reset(int line)
{
    line_t *L = &s_line[line];
    L->kc_since_us = 0;
    L->kc_n = L->kc_sum = 0;
    L->kc_min = L->kc_max = L->kc_other = 0;
    L->kc_keys = 0;
    L->kc_dialed = false;
}

/* Hung up from dial tone with nothing dialed: note what the mic side heard (lowest/average/highest level),
 * the codec's other channel, the keys recognized and the detector's gain. Short: PAYPHONE_MSG_LEN. */
static void key_check_log(int line)
{
    line_t *L = &s_line[line];
    int64_t us = L->kc_since_us ? esp_timer_get_time() - L->kc_since_us : 0;
    if (us >= KEY_CHECK_MIN_US && !L->kc_dialed) {
        char b[PAYPHONE_MSG_LEN];
        snprintf(b, sizeof(b), "no dial %ds: mic %u/%u/%u ch2 %u keys %u agc %d", (int)(us / 1000000),
                 L->kc_min, (unsigned)(L->kc_n ? L->kc_sum / L->kc_n : 0), L->kc_max, L->kc_other, L->kc_keys,
                 (int)L->det.agc_gain_q8);
        if (payphone_on_line(line)) payphone_logf(line, "%s", b);
        else ESP_LOGI(TAG, "line %d: %s", line, b);
    }
    key_check_reset(line);
}

static void enter_idle(int line)
{
    ESP_LOGD(TAG, "line %d: %s -> IDLE", line, telephony_state_name(s_line[line].state));
    /* Every hang-up path ends here: never carry an effect into the next call. */
    if (audio_voice_fx(line) != VOICE_FX_NONE) {
        ESP_LOGI(TAG, "line %d: clearing voice effect %s", line, voice_fx_name(audio_voice_fx(line)));
        audio_set_voice_fx(line, VOICE_FX_NONE);
    }
    s_line[line].call_fx = FX_NORMAL;
    s_line[line].bt_music_pass = false;
    s_line[line].seq = NULL;
    s_line[line].sig_meter = false;
    if (s_line[line].clk) { s_line[line].clk = false; timeclock_stop(line); }
    s_line[line].wx_until_us = 0;
    key_check_log(line);
    s_line[line].timer_n = 0;
    s_line[line].msg_active = false;
    s_line[line].timer_announce = false;
    s_line[line].timer_accepted = false;
    s_line[line].entry_alarm = false;
    s_line[line].alarm_announce = false;
    /* Whatever clip was playing (a digit, or "please deposit" cut off by the hang-up) ends now: a clip still
     * running when the handset is lifted again would make the next player_play() fail and leave the line silent. */
    player_stop_and_wait(line, 200);
    s_line[line].rb_clip = false;
    audio_tx_silence(line);
    s_line[line].state = TEL_IDLE;
    s_line[line].peer = PEER_NONE;
    s_line[line].pt_call = false;
    s_line[line].pt_n = 0;
    s_line[line].pt_buf[0] = '\0';
    s_line[line].pt_reorder = false;
    s_line[line].sip_collect = false;
    s_line[line].sip_local = false;
    s_line[line].sip_n = 0;
    s_line[line].dialing = false;
    s_line[line].dialout_tone = false;
    s_line[line].wrong_msg = 0;
    s_line[line].tone_return_us = 0;
    /* Digits that never made a code: what a misread dial or a hang-up too soon looks like. */
    if (s_line[line].coll.buf[0])
        ESP_LOGI(TAG, "line %d: hung up after dialing '%s'", line, s_line[line].coll.buf);
    dialplan_collector_reset(&s_line[line].coll);
    /* A payphone's credit lasts one pickup; coins still in the hopper go back,
     * unless a call was answered (coins dropped during it). */
    if (s_line[line].hopper_cents > 0) {
        bool ans = s_line[line].answered;
        uint8_t uc = payphone_cfg().unanswered_collect;
        bool code = uc == PAYPHONE_UNANSWERED_CODES && s_line[line].code_used;
        bool collect = ans || uc == PAYPHONE_UNANSWERED_COLLECT || code;
        payphone_relay(line, collect ? PAYPHONE_COLLECT : PAYPHONE_RETURN, s_line[line].hopper_cents,
                       ans ? "hung up after an answered call" :
                       code ? "hung up after a board code" :
                       collect ? "hung up, no call answered: collected as set" : "hung up, no call answered");
    }
    s_line[line].hopper_cents = 0;
    s_line[line].hopper_n = 0;
    s_line[line].coin_playing = false;
    s_line[line].coin_q_n = 0;
    s_line[line].coin_tail_until_us = 0;
    s_line[line].answered = false;
    s_line[line].code_used = false;
    s_line[line].credit_cents = 0;
    s_line[line].coin_held = false;
    s_line[line].coin_next_us = 0;
    s_line[line].coin_alert_us = 0;
    /* Deliberately does NOT touch AEC's enabled state. It's only ever
     * turned on by hand via the `aec`/`aec sweep` bring-up commands, and
     * stays on across hangup on purpose -- `aec sweep` needs a fresh call
     * to re-measure against, and forcing it off here would erase that
     * mid-investigation. (A prior version of this function auto-disabled
     * AEC here as a mitigation for a watchdog-panic hang seen right after
     * `aec sweep` + hangup; testing showed it didn't actually prevent that
     * hang -- the runaway starts before this function gets a chance to run
     * -- so it was only costing the "stays on for the next call" behavior
     * without buying real protection. `aec sweep` prints its own reminder
     * to run `aec off <line>` when done instead.) */
}

static void wifi_setup_go(int line);

static void enter_dialtone(int line)
{
    /* 888's message (or tone) is over: restart into Wi-Fi setup. */
    if (s_line[line].wifi_setup) wifi_setup_go(line);
    s_line[line].rep_stage = 0;
    s_line[line].hq_stage = 0;
    s_line[line].hq_next = 0;
    /* A readback digit finishing now would silence the dial tone below. */
    if (s_line[line].rb_clip) { player_stop_and_wait(line, 150); s_line[line].rb_clip = false; }
    ESP_LOGD(TAG, "line %d: %s -> DIALTONE", line, telephony_state_name(s_line[line].state));
    s_line[line].msg_active = false;
    s_line[line].wrong_msg = 0;
    audio_tx_tone(line, TONE_DIAL);
    if (!s_line[line].kc_since_us) s_line[line].kc_since_us = esp_timer_get_time();
    s_line[line].state = TEL_DIALTONE;
    s_line[line].peer = PEER_NONE;
    s_line[line].pt_call = false;
    s_line[line].pt_n = 0;
    s_line[line].pt_buf[0] = '\0';
    s_line[line].pt_reorder = false;
    s_line[line].sip_collect = false;
    s_line[line].sip_local = false;
    s_line[line].sip_n = 0;
    s_line[line].dialing = false;
    s_line[line].dialout_tone = false;
    s_line[line].tone_return_us = 0;
    dialplan_collector_reset(&s_line[line].coll);

    /* (Re)start the off-hook dwell clock. Read per entry rather than cached
     * at boot so a settings change applies to the next dial tone without a
     * reboot. Every path back to dial tone (hang-up of a call, inter-digit
     * timeout, clip finishing) comes through here, so the timer restarts
     * whenever the user is plausibly "back at the top" again -- only a
     * genuinely untouched handset accumulates the full dwell. */
    board_offhook_alert_t roh = board_offhook_alert_get();
    s_line[line].offhook_alert_at_us =
        roh.enabled ? esp_timer_get_time() + (int64_t)roh.seconds * 1000000 : 0;

    /* Intercom: same idea, and likewise self-invalidating -- only consulted
     * while still in DIALTONE, so dialling a digit cancels it. */
    board_intercom_t ic = board_intercom_get();
    s_line[line].intercom_at_us =
        (ic.enabled && NLINES_ACTIVE > 1) ? esp_timer_get_time() + (int64_t)ic.seconds * 1000000 : 0;
}

/* Which line the Bluetooth companion claims. Always line 0: the companion's
 * analog audio is wired to line 0's Vin/Vout on every board that has it --
 * SMD4/newphone by bench wiring, and SMD5 by its J12 header, whose pin table
 * names those nets Line0Vin/Line0Vout outright.
 *
 * History worth keeping, because this flipped twice: it was line 0, moved to
 * line 1 (2026-09-17) to stop a stray bt_enabled=true in NVS from silently
 * killing dial tone on the one line every board has, then moved back here
 * once the hardware was pinned down -- routing passthrough to line 1 while
 * the audio is physically on line 0 is just broken, and on a 2-line SMD5 it
 * would have been silently broken. The original safety concern is now handled
 * properly instead of by relocation: board_hw_config_get().has_bt_module says
 * whether the hardware even exists, so an enabled flag alone can no longer
 * claim a line (see bt_companion_active()). */
static int bt_companion_line(void)
{
    return 0;
}

/* Whether lifting the handset on `line` right now should hand it to the
 * Bluetooth companion instead of normal telephony. Deliberately checks
 * bt_connected, not just bt_companion_active() (enabled + a module fitted):
 * a board can sit with Bluetooth switched on for days with no phone actually
 * paired, and until this check existed that alone was enough to make line 0
 * permanently silent -- confirmed live 2026-09-27, `tone` played perfectly
 * over the exact same physical path that produced nothing on a real off-hook,
 * because BT_PASSTHROUGH was intercepting it with no live connection to hand
 * the line to. Matches the design intent written up in
 * archive/BLUETOOTH_AUDIO_UPGRADE.md: normal telephony should keep working
 * whenever Bluetooth isn't actively in use, not just whenever it's off. */
static void enter_bt_passthrough(int line);

static bool bt_companion_should_intercept(int line)
{
    if (line != bt_companion_line() || !bt_companion_active()) return false;
    /* Only a fresh pickup from idle. An off-hook while this line is ringing is
     * someone answering that call -- VoIP, local, or the Bluetooth phone's own
     * (on_offhook() handles all three) -- and must never be diverted into
     * passthrough instead. Before this check existed, lifting the handset to
     * answer a ringing VoIP call on line 0 would do exactly that whenever a
     * phone happened to be paired. */
    if (s_line[line].state != TEL_IDLE) return false;
    /* And only while the paired phone has a call up (e.g. placed from the
     * phone itself, audio routed here) or is playing music, whose audio
     * arrives on this line's earpiece directly and must not be mixed with
     * dial tone. With a phone merely connected the
     * pickup gets normal dial tone, so local codes and 1 + number dial-out
     * work -- a connected-but-idle passthrough was just dead air. */
    return bt_companion_get_status().bt_connected &&
           (bt_companion_call_live() || bt_companion_music_playing());
}

/* Confirmed 2026-09-15 on real bench hardware (then still on line 0 -- see
 * this file's git history and the correction above): normal off-hook
 * handling (enter_dialtone(), and later the 15s inter-digit timeout's
 * wrong-number tone) plays audio through this line's own codec DAC -- which
 * shares the exact same physical Vin node the Bluetooth companion's analog
 * bridge also drives. Two active DAC outputs fighting the same node isn't a
 * "wrong tone", it's electrical contention: real testing showed it
 * corrupting the Bluetooth audio and being a plausible cause of the phone's
 * SCO link dropping outright a few seconds after the dial-collector timeout
 * fired. While the companion is enabled, this line skips dial tone/digit
 * collection/the timeout entirely and just stays silent on its own DAC --
 * the whole point of the line right now is being a dumb analog passthrough
 * for the companion, not a rotary-dial line a user actually dials from. */
static void enter_bt_passthrough(int line)
{
    ESP_LOGD(TAG, "line %d: %s -> BT_PASSTHROUGH", line, telephony_state_name(s_line[line].state));
    audio_tx_silence(line);
    s_line[line].bt_music_pass = false;
    s_line[line].state = TEL_BT_PASSTHROUGH;
    s_line[line].peer = PEER_NONE;
    s_line[line].dialing = false;
    s_line[line].dialout_tone = false;
    s_line[line].tone_return_us = 0;
    dialplan_collector_reset(&s_line[line].coll);
}

void telephony_force_recover(int line)
{
    if (line < 0 || line >= NLINES) return;
    s_line[line].tone_return_us = 0;
    if (line_offhook(line)) {
        enter_dialtone(line);
    } else {
        enter_idle(line);
    }
    ESP_LOGI(TAG, "line %d: forced recovery to %s", line, telephony_state_name(s_line[line].state));
}

static volatile bool s_monitor_suppress;

void telephony_set_monitor_suppress(bool on)
{
    s_monitor_suppress = on;
    ESP_LOGI(TAG, "monitor suppress %s", on ? "ON (digits dropped before dial plan)" : "off");
}

static void play_transient(int line, call_progress_t tone, uint32_t ms,
                           tel_state_t state, tel_state_t return_state)
{
    ESP_LOGD(TAG, "line %d: %s -> %s (transient tone %u ms, then %s)", line,
             telephony_state_name(s_line[line].state), telephony_state_name(state),
             (unsigned)ms, telephony_state_name(return_state));
    audio_tx_tone(line, tone);
    s_line[line].state = state;
    s_line[line].tone_return_us = esp_timer_get_time() + (int64_t)ms * 1000;
    s_line[line].tone_return_state = return_state;
}

/* persistent tone until hangup (e.g. busy / call-ended reorder) */
static void play_persistent(int line, call_progress_t tone, tel_state_t state)
{
    ESP_LOGD(TAG, "line %d: %s -> %s (persistent tone until hangup)", line,
             telephony_state_name(s_line[line].state), telephony_state_name(state));
    audio_tx_tone(line, tone);
    s_line[line].state = state;
    s_line[line].tone_return_us = 0;
}

/* ---- payphone (payphone.h) ---- */

/* True when a call on `line` has to wait for coins. */
static bool coin_needed(int line)
{
    payphone_cfg_t c = payphone_cfg();
    return payphone_on_line(line) && c.coin_required && s_line[line].credit_cents < c.price_cents;
}

/* Which dial-plan results the coin rule holds back: calls always, and with
 * "codes free" off, every code. */
static bool action_needs_coin(const dialplan_action_t *a, const char *dialed)
{
    switch (a->kind) {
        case ACT_NONE:
        case ACT_WRONG_NUMBER:
            return false;
        case ACT_CALL_LINE:
        case ACT_VOIP_DIAL:
        case ACT_BT_DIAL:
        case ACT_HOME_CALL:
        case ACT_LOCAL_CALL:
            return true;
        default:
            return !payphone_code_free(dialed);
    }
}

static bool action_is_call(const dialplan_action_t *a)
{
    return a->kind == ACT_CALL_LINE || a->kind == ACT_VOIP_DIAL ||
           a->kind == ACT_BT_DIAL || a->kind == ACT_HOME_CALL || a->kind == ACT_LOCAL_CALL;
}

static void clip_done_cb(int line, void *ctx);

/* Quiet between the last coin's message and the held number being dialed again. */
#define COIN_REDIAL_MS 1000

/* Pause after lifting the handset before "please deposit" starts (the general clip lead-in is 1.5 s). */
#define COIN_PROMPT_LEAD_IN_MS 1000

/* The "please deposit" message, or with no audio for it yet, silence until
 * the next try (the Payphone tab says the clip is missing). */
static void coin_prompt(int line)
{
    int64_t now = esp_timer_get_time();
    s_line[line].coin_next_us = 0;
    player_stop_and_wait(line, 200);   /* a clip still winding down would make this one fail */
    if (player_play_lead(line, PAYPHONE_DEPOSIT_CLIP, COIN_PROMPT_LEAD_IN_MS, clip_done_cb, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "line %d: couldn't start the deposit message; trying again in 1 s", line);
        audio_tx_silence(line);
        s_line[line].coin_next_us = now + 1000000;
    }
}

/* Off-hook with no credit, or a call that needs more: no dial tone, the
 * message instead. Digits still work (the board's own codes may be free). */
static void enter_coin_wait(int line)
{
    if (s_line[line].rb_clip) { player_stop_and_wait(line, 150); s_line[line].rb_clip = false; }
    ESP_LOGD(TAG, "line %d: %s -> COIN_WAIT", line, telephony_state_name(s_line[line].state));
    audio_tx_silence(line);
    s_line[line].state = TEL_COIN_WAIT;
    s_line[line].peer = PEER_NONE;
    s_line[line].dialing = false;
    s_line[line].dialout_tone = false;
    s_line[line].tone_return_us = 0;
    s_line[line].seq = NULL;
    dialplan_collector_reset(&s_line[line].coll);
    board_offhook_alert_t roh = board_offhook_alert_get();
    s_line[line].coin_alert_us =
        roh.enabled ? esp_timer_get_time() + (int64_t)roh.seconds * 1000000 : 0;
    coin_prompt(line);
}

/* Leaves the "please deposit" message (it may be mid-sentence). */
static void coin_wait_end(int line)
{
    player_stop_and_wait(line, 150);
    s_line[line].coin_next_us = 0;
    s_line[line].coin_alert_us = 0;
}

/* The clip for a coin of `cents`: its own, or the general thank-you; "" for none. */
static const char *coin_clip_for(const payphone_cfg_t *c, int cents)
{
    if (!c->coin_msg) return "";
    int i = payphone_coin_index(cents);
    if (i >= 0 && c->coin_clip[i][0]) return c->coin_clip[i];
    return PAYPHONE_THANKS_CLIP;
}

static void enter_dialtone(int line);
static esp_err_t play_clip_any_ext(int line, const char *name);
static esp_err_t play_clip_any_ext_ex(int line, const char *name, bool now);

/* A coin's clip starts at once (no lead-in pause: nobody wants to wait while feeding coins), and
 * the line remembers it is playing so the next coin's clip can queue behind it. */
static esp_err_t coin_clip_start(int line, const char *clip)
{
    esp_err_t err = play_clip_any_ext_ex(line, clip, true);
    if (err == ESP_OK) {
        s_line[line].coin_playing = true;
        s_line[line].coin_play_until_us = esp_timer_get_time() + 6000000;
        s_line[line].coin_tail_until_us = 0;
    }
    return err;
}

static bool coin_clip_busy(int line)
{
    if (!s_line[line].coin_playing) return false;
    if (esp_timer_get_time() < s_line[line].coin_play_until_us) return true;
    s_line[line].coin_playing = false;      /* cut off without a done callback: forget it */
    s_line[line].coin_q_n = 0;
    return false;
}

/* Once one coin's clip ends, the next waiting coin's starts straight away. */
static void coin_q_play_next(int line)
{
    while (s_line[line].coin_q_n > 0) {
        int idx = s_line[line].coin_q[0];
        for (int k = 1; k < s_line[line].coin_q_n; k++) s_line[line].coin_q[k - 1] = s_line[line].coin_q[k];
        s_line[line].coin_q_n--;
        payphone_cfg_t c = payphone_cfg();
        const char *clip = (idx >= 0 && idx < PAYPHONE_COINS && c.coin_clip[idx][0]) ? c.coin_clip[idx]
                                                                                    : PAYPHONE_THANKS_CLIP;
        if (coin_clip_start(line, clip) == ESP_OK) return;
    }
}

/* The bell's level over the last ring, a number per 22 ms: what nickel or dime was decided from. */
static void log_coin_ring(int line, int cents)
{
    int n = s_line[line].coin_ring_n;
    s_line[line].coin_ring_n = 0;
    if (cents == 25 && s_line[line].coin_bells) {
        ESP_LOGI(TAG, "line %d: gong: %u windows, level %u", line, s_line[line].coin.bell.gong_heard,
                 s_line[line].coin.bell.gong_level / 16);
        return;
    }
    if (!n || !s_line[line].coin_bells) return;
    char b[160];
    int at = 0;
    for (int i = 0; i < n && at < (int)sizeof(b) - 7; i++)
        at += snprintf(b + at, sizeof(b) - at, " %u", s_line[line].coin.bell.hist[i] / 16);
    ESP_LOGI(TAG, "line %d: bell%s:%s", line, cents ? "" : ", not a coin", b);
}

static void on_coin(int line, int cents, payphone_src_t src)
{
    if (src == PAYPHONE_SRC_BELL) {
        log_coin_ring(line, cents);
        if (!cents) return;
    }
    payphone_cfg_t c = payphone_cfg();
    if (!payphone_on_line(line)) return;
    if (cents < 0) {
        payphone_logf(line, "coin tones not recognized (%d beeps)", -cents);
        return;
    }
    tel_state_t st = s_line[line].state;
    bool up = st != TEL_IDLE && st != TEL_RINGING;
    if (up) {
        s_line[line].credit_cents += cents;
        s_line[line].hopper_cents += cents;
        s_line[line].hopper_n++;
    }
    payphone_coin_seen(line, cents, src, s_line[line].credit_cents);
    webhook_eventf("coin", line, "%d", cents);
    activity_log("Line %d: %d c coin (%s)", line + 1, cents, payphone_src_name(src));
    /* A coin with the handset down buys nothing: give it back. */
    if (!up) {
        if (src == PAYPHONE_SRC_BOARD) payphone_relay(line, PAYPHONE_RETURN, cents, "handset down");
        return;
    }
    /* "Collect each coin as it drops": nothing is held for later. */
    if (c.coin_mode == PAYPHONE_COINS_IMMEDIATE && s_line[line].hopper_cents >= cents) {
        s_line[line].hopper_cents -= cents;
        if (s_line[line].hopper_n > 0) s_line[line].hopper_n--;
        payphone_relay(line, PAYPHONE_COLLECT, cents, "collected as it dropped");
    }
    /* Too many coins piled in the hopper jam it when they all come out at once: at the limit, let them go. */
    if (c.coin_limit && s_line[line].hopper_n >= c.coin_limit && s_line[line].hopper_cents > 0) {
        int amt = s_line[line].hopper_cents;
        payphone_relay(line, c.limit_collect ? PAYPHONE_COLLECT : PAYPHONE_RETURN, amt,
                       c.limit_collect ? "coin limit reached: collected" : "coin limit reached: returned");
        if (!c.limit_collect) {   /* handed back: no longer credit */
            s_line[line].credit_cents -= amt;
            if (s_line[line].credit_cents < 0) s_line[line].credit_cents = 0;
        }
        s_line[line].hopper_cents = 0;
        s_line[line].hopper_n = 0;
    }

    const char *clip = coin_clip_for(&c, cents);
    /* Another coin's clip is playing: this one's is said right after it. */
    if (clip[0] && coin_clip_busy(line)) {
        if (s_line[line].coin_q_n < COIN_Q_MAX)
            s_line[line].coin_q[s_line[line].coin_q_n++] = (int8_t)payphone_coin_index(cents);
        return;
    }
    s_line[line].coin_q_n = 0;
    /* In the quiet after a coin's clip, before dial tone returns, the next coin is said at once too. */
    bool in_tail = st == TEL_PLAYING && esp_timer_get_time() < s_line[line].coin_tail_until_us;
    if (st == TEL_COIN_WAIT) {
        bool paid = !coin_needed(line);
        if (!paid && !clip[0]) return;   /* keep asking */
        coin_wait_end(line);
        if (clip[0] && coin_clip_start(line, clip) == ESP_OK) {
            /* Paid: TEL_PLAYING goes on to dial tone when the clip ends.
             * Short: back to asking for the rest when it ends. */
            if (paid) s_line[line].state = TEL_PLAYING;
            return;
        }
        if (paid && s_line[line].coin_held) {
            /* No coin message: a moment of quiet, then the held number (the tone-return check). */
            s_line[line].state = TEL_PLAYING;
            s_line[line].tone_return_us = esp_timer_get_time() + (int64_t)COIN_REDIAL_MS * 1000;
            s_line[line].tone_return_state = TEL_DIALTONE;
        } else if (paid) enter_dialtone(line);
        else coin_prompt(line);
    } else if ((st == TEL_DIALTONE || in_tail) && clip[0]) {
        s_line[line].tone_return_us = 0;     /* cancel the dial-tone return pending after the last clip */
        audio_tx_silence(line);
        s_line[line].seq = NULL;
        if (coin_clip_start(line, clip) == ESP_OK) s_line[line].state = TEL_PLAYING;
        else enter_dialtone(line);
    }
}

/* 2min compiled fallback -- board_record_max_ms_get() returns whatever was
 * set via Settings -> Record message once it's been saved there. No warning
 * beeps before the cutoff (tried that, read as more alarming than helpful
 * for a generous limit like this) -- the recording just ends; the prompt
 * text tells the caller the limit up front instead. */
#define RECORD_MAX_MS_DEFAULT 120000

/* Silence after a clip (operator, timer message, pi, ...) before dial tone
 * returns. The pause before a clip starts is the player's PROMPT_LEAD_IN_MS. */
#define CLIP_TAIL_MS 2000
/* After a coin's clip dial tone comes back almost at once: a real phone's dial tone isn't interrupted by a coin. */
#define COIN_TAIL_MS 300

/* Answering machine's own greeting (212) -- short by nature (it's a greeting,
 * not a message), no per-board setting for it, unlike the caller's own
 * message length (board_am_get().max_ms, user-configurable). */
#define AM_GREETING_MAX_MS 60000

/* Trailing-silence auto-stop shared by every recording purpose below: even
 * 5000ms was still cutting real messages short on an ordinary pause mid-
 * message (confirmed live -- a caller got cut off around 15s into a 30s-max
 * recording, well before anything close to silent for that whole stretch).
 * 8000ms gives real room to think without sitting through the full max_ms on
 * every short message that just ends with a quiet hangup. */
#define RECORD_SILENCE_MS 8000
#define REC_MIN_MS        2000   /* 211 and answering machine messages shorter than this are deleted */
#define REC_BYTES_PER_MS  8      /* recordings are 8 kHz mu-law, 1 byte a sample */

void telephony_am_greeting_name(char *out, size_t len, int line)
{
    snprintf(out, len, "am_greeting_l%d.wav", line);
}

/* Mirrors rec_name_timestamped() but with its own "voicemail_" prefix
 * (changed 2026-09-14 from a "rec_l<N>_am_" tag -- see storage.c's
 * is_protected_asset() and webui.c's is_user_recording(), both updated to
 * match "voicemail_" as an ordinary, evictable recording alongside "rec_",
 * same treatment as before, just its own readable prefix instead of a tag
 * buried after a line number). No line number, same reasoning as
 * rec_name_timestamped(). */
static void rec_name_voicemail(char *out, size_t out_len)
{
    time_t now = time(NULL);
    if (now < 1700000000) {
        snprintf(out, out_len, "voicemail_boot%lld.wav",
                 (long long)(esp_timer_get_time() / 1000));
        return;
    }
    struct tm t;
    localtime_r(&now, &t);   /* local wall clock -- see the note on naming below */
    snprintf(out, out_len, "voicemail_%04d%02d%02d_%02d%02d%02d.wav",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
             t.tm_hour, t.tm_min, t.tm_sec);
}

/* 211: actually start capturing to storage. Factored out of
 * ACT_RECORD_ARCHIVE so the tick loop's tone-return path (after the beep)
 * can call it too, without duplicating the recorder_start()/failure logic. */
static void start_recording_archive(int line)
{
    rec_name_timestamped(s_line[line].rec_name, sizeof(s_line[line].rec_name));
    audio_tx_silence(line);
    uint32_t max_ms = board_record_max_ms_get(RECORD_MAX_MS_DEFAULT);
    if (recorder_start(line, s_line[line].rec_name, max_ms, RECORD_SILENCE_MS,
                       rec_done_cb, (void *)(intptr_t)REC_ARCHIVE) == ESP_OK) {
        s_line[line].state = TEL_RECORDING;
    } else {
        ESP_LOGW(TAG, "line %d: record-to-archive couldn't start", line);
        play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
    }
}

/* 212: record this line's own answering-machine greeting. Fixed filename
 * (overwrites the previous greeting directly, like a real answering machine
 * -- reviewed/re-recorded via the web UI's playback, not a phone-side
 * confirm loop) -- see archive/ANSWERING_MACHINE.md. */
static void start_recording_greeting(int line)
{
    telephony_am_greeting_name(s_line[line].rec_name, sizeof(s_line[line].rec_name), line);
    audio_tx_silence(line);
    if (recorder_start(line, s_line[line].rec_name, AM_GREETING_MAX_MS, RECORD_SILENCE_MS,
                       rec_done_cb, (void *)(intptr_t)REC_GREETING) == ESP_OK) {
        s_line[line].state = TEL_RECORDING;
    } else {
        ESP_LOGW(TAG, "line %d: greeting recording couldn't start", line);
        play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
    }
}

/* Beep cue before recording starts -- a single clean tone
 * (TONE_ANSWERING_BEEP), not TONE_CONFIRM's triple stutter (that read as a
 * generic "confirmation chime," not an answering-machine beep -- confirmed
 * live). Runs whether or not a prompt/greeting played first. Purpose-generic
 * -- which start_recording_*() the tick loop calls once this beep's timer
 * expires is driven by rec_purpose, set by the caller before this runs. */
#define RECORD_BEEP_MS 600
static void start_record_beep(int line)
{
    play_transient(line, TONE_ANSWERING_BEEP, RECORD_BEEP_MS, TEL_RECORD_BEEP, TEL_RECORDING);
}

/* Starts ringing `line` for an incoming call (local peer or VoIP) -- or, if
 * board_quiet_hours_active() (board.h) says it's currently quiet time,
 * skips the physical ring entirely and sets ring_am_cfg so the very next
 * FSM tick treats this exactly like a call that's already used up its ring
 * count (see the eligibility check in fsm_task() below), routing it
 * straight to the answering machine (auto_answer()) instead. Applies
 * regardless of whether Answering Machine is itself enabled/configured for
 * this line -- during quiet hours there's nowhere else to send an incoming
 * call, and auto_answer() already degrades gracefully with no greeting
 * recorded (straight to a beep, then record). Shared by start_local_call()
 * and on_voip_incoming() so this only lives in one place. */
static void start_ring(int line, bool intercom)
{
    s_line[line].ring_started_us = esp_timer_get_time();
    if (board_quiet_hours_active()) {
        board_am_cfg_t am = board_am_get(line);
        if (am.enabled) {
            /* Answering machine is set up: take the call silently, as if the
             * ring count had already run out. */
            s_line[line].ring_am_cfg = (board_am_cfg_t){
                .enabled = true, .rings = 0, .other_line = true, .max_ms = am.max_ms,
            };
        } else {
            /* No answering machine: stay silent and simply never answer. The
             * caller keeps hearing ringback until they give up, which reads
             * as "nobody's home" -- deliberately not a busy signal, which
             * would suggest someone is awake and on the phone. Forcing the
             * AM on here instead would quietly pile up messages the owner
             * never set up and may not know to check. */
            s_line[line].ring_am_cfg = (board_am_cfg_t){ .enabled = false };
        }
        return; /* no ag1170_ring_start() -- stay silent either way */
    }
    {   /* the region's ring cadence (Settings -> General -> tone region) */
        const tone_cadence_t *rc = tones_region_ring_cadence();
        ag1170_set_ring_pattern(rc->phase_ms, rc->n_phases);
    }
    if (intercom) ag1170_ring_start_intercom(line);
    else          ag1170_ring_start(line);
    s_line[line].ring_am_cfg = board_am_get(line);
}

/* ---- inter-line local call ---- */
static void start_local_call_ex(int caller, int target, voice_effect_t fx, bool intercom)
{
    if (target < 0 || target >= NLINES || target == caller) {
        play_transient(caller, TONE_REORDER, 3000, TEL_REORDER, TEL_DIALTONE);
        return;
    }
    if (s_line[target].state != TEL_IDLE || line_offhook(target)) {
        play_persistent(caller, TONE_BUSY, TEL_BUSY);
        return;
    }
    /* ring the target, give caller ringback */
    s_line[target].state = TEL_RINGING;
    s_line[target].peer  = caller;
    start_ring(target, intercom);

    s_line[caller].state = TEL_RINGBACK;
    s_line[caller].peer  = target;
    s_line[caller].call_fx = fx;
    audio_tx_tone(caller, TONE_RINGBACK);
    ESP_LOGI(TAG, "line %d calling line %d (fx=%d)", caller, target, fx);
    activity_log(intercom ? "Line %d rang line %d (intercom)" : "Line %d called line %d", caller + 1, target + 1);
    webhook_eventf("ring", target, "line %d", caller);
}

static void start_local_call(int caller, int target, voice_effect_t fx)
{
    start_local_call_ex(caller, target, fx, false);
}

/* Same effect for everyone in the call: both lines of a local bridge (each
 * shapes the other's voice), or this line alone for VoIP, where it covers both
 * directions -- the far end's voice in this earpiece, and this mic's uplink. */
/* One serial-monitor line of levels through `line`'s effect since the last
 * report (what its earpiece heard, then what the far end got). */
static void log_fx_stats(int line, const char *why)
{
    voice_fx_t fx = audio_voice_fx(line);
    if (fx == VOICE_FX_NONE) return;
    voice_fx_stats_t d, u;
    audio_voice_fx_stats(line, true, &d);
    audio_voice_fx_stats(line, false, &u);
    ESP_LOGI(TAG, "line %d fx %s (%s): earpiece in/out rms %u/%u peak %d/%d limited %u; "
             "uplink in/out rms %u/%u peak %d/%d limited %u",
             line, voice_fx_name(fx), why,
             (unsigned)d.in_rms, (unsigned)d.out_rms, (int)d.in_peak, (int)d.out_peak, (unsigned)d.limited,
             (unsigned)u.in_rms, (unsigned)u.out_rms, (int)u.in_peak, (int)u.out_peak, (unsigned)u.limited);
}

static void set_call_voice_fx(int line, voice_fx_t fx)
{
    int peer = s_line[line].peer;
    log_fx_stats(line, "switching");
    ESP_LOGI(TAG, "line %d: voice effect %s -> %s (peer %d)", line,
             voice_fx_name(audio_voice_fx(line)), voice_fx_name(fx), peer);
    if (audio_set_voice_fx(line, fx) != ESP_OK) {
        ESP_LOGW(TAG, "line %d: not enough memory for a voice effect", line);
        return;
    }
    if (peer >= 0 && peer < NLINES) audio_set_voice_fx(peer, fx);
    activity_log("Line %d: voice effect %s", line + 1, voice_fx_name(fx));
}

static voice_fx_t voice_fx_for(voice_effect_t e)
{
    switch (e) {
    case FX_HIGH:  return VOICE_FX_CHIPMUNK;
    case FX_DALEK: return VOICE_FX_DALEK;
    default:       return VOICE_FX_NONE;
    }
}

/* In-call effect keys (telephony.h). The default key is the effect's own
 * number. */
static const voice_fx_t KEYED_FX[TEL_FX_KEYED] = {
    VOICE_FX_NONE, VOICE_FX_CHIPMUNK, VOICE_FX_ROBOT, VOICE_FX_DALEK, VOICE_FX_TREMOLO,
};
static char s_fx_key[TEL_FX_KEYED] = { '0', '2', '5', '1', '6' };

static int keyed_index(int fx)
{
    for (int i = 0; i < TEL_FX_KEYED; i++) if ((int)KEYED_FX[i] == fx) return i;
    return -1;
}

static bool fx_key_ok(char k) { return (k >= '0' && k <= '9') || k == '*' || k == '#'; }

static void fx_keys_load(void)
{
    char k[TEL_FX_KEYED];
    memcpy(k, s_fx_key, sizeof(k));
    board_voice_fx_keys_get(k, TEL_FX_KEYED);
    for (int i = 0; i < TEL_FX_KEYED; i++) {
        bool dup = false;
        for (int j = 0; j < i; j++) dup |= (k[j] == k[i]);
        if (fx_key_ok(k[i]) && !dup) s_fx_key[i] = k[i];
    }
}

void telephony_fx_keys(telephony_fx_key_t *out)
{
    for (int i = 0; i < TEL_FX_KEYED; i++) {
        out[i].fx = (int)KEYED_FX[i];
        out[i].key = s_fx_key[i];
        out[i].def = (char)('0' + (int)KEYED_FX[i]);
    }
}

char telephony_fx_key(int fx)
{
    int i = keyed_index(fx);
    return i < 0 ? '\0' : s_fx_key[i];
}

esp_err_t telephony_fx_key_set(int fx, char key)
{
    int i = keyed_index(fx);
    if (i < 0) return ESP_ERR_INVALID_ARG;
    if (!key) key = (char)('0' + fx);
    if (!fx_key_ok(key)) return ESP_ERR_INVALID_ARG;
    for (int j = 0; j < TEL_FX_KEYED; j++)
        if (j != i && s_fx_key[j] == key) return ESP_ERR_INVALID_STATE;
    s_fx_key[i] = key;
    return board_voice_fx_keys_set(s_fx_key, TEL_FX_KEYED);
}

/* A key pressed (or dialled, on a rotary phone) during a call: an effect's
 * key (telephony_fx_keys()) switches to it, the normal key turns it off, the
 * rest do nothing. Set, not toggle: the tone also reaches the other
 * phone and can echo back into its own detector, and a second "set Dalek" is
 * harmless where a toggle would flip it straight back off. */
static void in_call_key(int line, char ch)
{
    if (!board_voice_fx_enabled_get()) return;
    int i = 0;
    while (i < TEL_FX_KEYED && s_fx_key[i] != ch) i++;
    if (i == TEL_FX_KEYED) return;
    voice_fx_t fx = KEYED_FX[i];
    ESP_LOGI(TAG, "line %d: in-call key '%c' -> %s (mic %u, earpiece %u)", line, ch,
             voice_fx_name(fx), s_line[line].mic_hold, s_line[line].ear_hold);
    if (audio_voice_fx(line) == fx) return;
    set_call_voice_fx(line, fx);
}

static void connect_bridge(int a, int b)
{
    audio_tx_bridge(a, b, true);
    audio_tx_bridge(b, a, true);
    s_line[a].state = TEL_INCALL;
    s_line[b].state = TEL_INCALL;
    s_line[a].peer = b;
    s_line[b].peer = a;
    ESP_LOGI(TAG, "bridge %d <-> %d", a, b);
    /* 322 or 324 picked an effect when dialling; whichever side dialled holds it. */
    voice_effect_t fx = s_line[a].call_fx != FX_NORMAL ? s_line[a].call_fx : s_line[b].call_fx;
    ESP_LOGI(TAG, "bridge %d <-> %d: dialled effect %d, effects %s", a, b, (int)fx,
             board_voice_fx_enabled_get() ? "enabled" : "disabled");
    if (fx != FX_NORMAL && board_voice_fx_enabled_get()) set_call_voice_fx(a, voice_fx_for(fx));
}

/* tear down whatever `line` is doing; notify peer appropriately */
static void end_call(int line)
{
    int peer = s_line[line].peer;

    s_line[line].seq = NULL;
    log_fx_stats(line, "call ended");
    if (peer >= 0 && peer < NLINES) log_fx_stats(peer, "call ended");
    audio_set_voice_fx(line, VOICE_FX_NONE);
    s_line[line].call_fx = FX_NORMAL;
    if (peer >= 0 && peer < NLINES) {
        audio_set_voice_fx(peer, VOICE_FX_NONE);
        s_line[peer].call_fx = FX_NORMAL;
    }

    /* Hanging up the handset during a Bluetooth call ends that call on the
     * phone, as with any headset. Only for a real call -- passthrough with
     * just music playing (A2DP, no HF call) is left alone: with no call (and no
     * dial still on its way to the phone) this does nothing. */
    if (s_line[line].state == TEL_BT_PASSTHROUGH) bt_companion_end_call();

    /* Capture before anything below tears down state/peer. */
    if (peer >= 0 && peer < NLINES) {
        activity_log("Line %d: call with line %d ended", line + 1, peer + 1);
    } else if (peer == PEER_VOIP) {
        activity_log("Line %d: VoIP call ended", line + 1);
    } else {
        activity_log("Line %d: call ended", line + 1);
    }

    audio_tx_bridge(line, peer, false);
    audio_tx_silence(line);
    audio_set_uplink_inject(line, false); /* no-op unless the answering machine had it on -- see auto_answer() */
    voip_hangup(line);
    if (s_line[line].state == TEL_PLAYING ||
        s_line[line].state == TEL_TIMER_ENTRY ||
        s_line[line].state == TEL_PLAYING_RECORD_PROMPT) player_stop(line);
    if (s_line[line].state == TEL_RECORDING) recorder_stop(line);
    s_line[line].rec_purpose = REC_NONE;

    if (peer >= 0 && peer < NLINES) {
        switch (s_line[peer].state) {
            case TEL_RINGING:     /* callee never answered */
                ag1170_ring_stop(peer);
                enter_idle(peer);
                break;
            case TEL_INCALL:      /* connected -> tell peer call ended */
                audio_tx_bridge(peer, line, false);
                if (line_offhook(peer)) {
                    /* Dial tone, ready to dial again at once, not a persistent reorder that needs a hang-up
                     * first: the same as a VoIP call whose far end hangs up (IN_VOIP_CLOSED). This is a
                     * private extension line, not a PSTN trunk. */
                    enter_dialtone(peer);
                } else {
                    enter_idle(peer);
                }
                break;
            case TEL_RINGBACK:    /* caller waiting on us */
                play_persistent(peer, TONE_REORDER, TEL_REORDER);
                s_line[peer].peer = PEER_NONE;
                break;
            default:
                break;
        }
    }
    enter_idle(line);
}

/* Answering machine: capture a caller's message on `rec_line` -- their own
 * line for a local-peer call (their mic really does carry their voice), or
 * the auto-answered line itself for a VoIP call (their voice only exists as
 * decoded downlink audio there -- see recorder_start_downlink() and
 * audio_add_extwrite_tap()'s doc comment for why the recorder taps ahead of
 * this line's own (silenced) TX rather than behind it). `for_line` names
 * whose mailbox this is (the line being called), for the filename and the
 * max-length setting -- differs from rec_line only in the local-peer case.
 * On failure, end_call(rec_line) rather than a confirm tone: there's no
 * local human on rec_line to play one to in the VoIP case, and in the local
 * case it'd be a strange thing for the *caller* to hear after already
 * being told to leave a message. */
static void start_recording_voicemail(int rec_line, int for_line)
{
    rec_name_voicemail(s_line[rec_line].rec_name, sizeof(s_line[rec_line].rec_name));
    audio_tx_silence(rec_line);
    board_am_cfg_t cfg = board_am_get(for_line);
    bool downlink = (s_line[rec_line].peer == PEER_VOIP);
    esp_err_t err = downlink
        ? recorder_start_downlink(rec_line, s_line[rec_line].rec_name, cfg.max_ms,
                                  RECORD_SILENCE_MS, rec_done_cb, (void *)(intptr_t)REC_VOICEMAIL)
        : recorder_start(rec_line, s_line[rec_line].rec_name, cfg.max_ms,
                         RECORD_SILENCE_MS, rec_done_cb, (void *)(intptr_t)REC_VOICEMAIL);
    if (err == ESP_OK) {
        s_line[rec_line].state = TEL_RECORDING;
    } else {
        ESP_LOGW(TAG, "line %d: answering-machine recording couldn't start", rec_line);
        end_call(rec_line);
    }
}

/* Answering machine: no one answered within the configured ring count (see
 * the ring-counter in the FSM tick loop below). Always called with the line
 * that was actually ringing -- VoIP or local peer. */
static void auto_answer(int line)
{
    /* One-shot: for a call from the other line this line deliberately stays in TEL_RINGING (see below),
     * so without this the tick loop's "enough rings have passed" test stayed true and called us again
     * every 10 ms -- restarting the greeting each time until it fell back to a bare beep. */
    s_line[line].ring_started_us = 0;
    ag1170_ring_stop(line);
    int peer = s_line[line].peer;
    int rec_line;

    if (peer == PEER_VOIP) {
        if (voip_answer(line) != ESP_OK) {
            enter_idle(line);
            return;
        }
        /* Loop this line's own TX (whatever player_play()/start_record_beep()
         * below select -- SRC_EXTERNAL for the greeting, SRC_TONE for the
         * beep) back into its uplink -- normally audio_rx_read()/the RTP tx
         * task reads the real mic, which is just room silence with no one
         * physically holding the handset. inject_uplink mirrors txL/txR
         * regardless of which source is currently selected, so nothing
         * else needs to pick a source here. See audio_set_uplink_inject()'s
         * doc comment in audio.h. */
        audio_set_uplink_inject(line, true);
        rec_line = line;
    } else if (peer >= 0 && peer < NLINES) {
        /* The CALLER's own line does the playing/recording -- their mic
         * really does carry their voice, same as any other local
         * recording. `line` (the called line) deliberately stays in
         * TEL_RINGING with peer still set, bell already silenced above --
         * so a real pickup on it still hits on_offhook()'s normal
         * RINGING/local-peer branch, which knows to treat that as a
         * barge-in on `peer` (see am_active()) instead of a plain
         * connect_bridge(). */
        rec_line = peer;
    } else {
        enter_idle(line);
        return;
    }

    activity_log("Line %d: answering machine picked up (%s)", line + 1,
                 peer == PEER_VOIP ? "VoIP" : "other line");
    webhook_event("answering_machine", line, peer == PEER_VOIP ? "VoIP" : "other line");
    s_line[rec_line].rec_purpose = REC_VOICEMAIL;
    s_line[rec_line].am_bargein = false;
    /* This line's own recording (dial 899) first, then the shared default
     * (text-to-speech if generated, else the one built into the firmware),
     * then just the beep -- same fallback 211 uses when RECORD_PROMPT_NAME
     * doesn't exist. */
    char greeting[STORAGE_MAX_NAME];
    telephony_am_greeting_name(greeting, sizeof(greeting), line);
    if (player_play(rec_line, greeting, clip_done_cb, NULL) == ESP_OK ||
        player_play(rec_line, AM_DEFAULT_GREETING_NAME, clip_done_cb, NULL) == ESP_OK) {
        s_line[rec_line].state = TEL_PLAYING_RECORD_PROMPT;
    } else {
        start_record_beep(rec_line);
    }
}

/* Plays `name`, or the same name with .wav/.mp3 swapped if that's what the
 * board actually has. The built-in 412 clip moved from dialup.mp3 to
 * dialup.wav: a board's saved dial codes keep the old name, and only a USB
 * flash rewrites the bundled audio (an over-the-air update doesn't), so
 * either name can be the one present. */
static esp_err_t play_clip_any_ext_ex(int line, const char *name, bool now)
{
    esp_err_t (*play)(int, const char *, player_done_cb_t, void *) = now ? player_play_now : player_play;
    esp_err_t err = play(line, name, clip_done_cb, NULL);
    size_t n = strlen(name);
    if (err != ESP_ERR_NOT_FOUND || n < 5 || n >= STORAGE_MAX_NAME) return err;
    char alt[STORAGE_MAX_NAME];
    memcpy(alt, name, n + 1);
    if (!strcasecmp(alt + n - 4, ".mp3"))      memcpy(alt + n - 4, ".wav", 4);
    else if (!strcasecmp(alt + n - 4, ".wav")) memcpy(alt + n - 4, ".mp3", 4);
    else return err;
    return play(line, alt, clip_done_cb, NULL);
}

static esp_err_t play_clip_any_ext(int line, const char *name) { return play_clip_any_ext_ex(line, name, false); }

/* ---- wrong number ---- */

/* True when a wrong-number message exists (its own, or the one baked into the build; a .wav or .mp3). */
static bool wrong_number_clip_exists(void)
{
    size_t sz = 0;
    return storage_where(WRONG_NUMBER_CLIP, &sz) != STORAGE_WHERE_NONE ||
           storage_where("wrong_number.mp3", &sz) != STORAGE_WHERE_NONE;
}

/* A number that can't be completed. Where the region has the three-tone intercept signal it plays
 * first; then the spoken message if there is one; then fast busy until the handset goes down. With
 * neither tone nor message: 3 s of fast busy and back to dial tone. */
static void start_wrong_number(int line)
{
    bool clip = wrong_number_clip_exists();
    if (tones_region_has_intercept()) {
        s_line[line].wrong_msg = 1;
        /* with a message, a little quiet after the tone before the voice starts */
        play_transient(line, TONE_INTERCEPT, TONE_INTERCEPT_MS + (clip ? 150 : 0), TEL_REORDER, TEL_REORDER);
    } else if (clip) {
        s_line[line].wrong_msg = 1;
        play_transient(line, TONE_NONE, 100, TEL_REORDER, TEL_REORDER);
    } else {
        s_line[line].wrong_msg = 0;
        play_transient(line, TONE_REORDER, 3000, TEL_REORDER, TEL_DIALTONE);
    }
}

/* ---- spoken digits ---- */

/* The clip for a digit ("5" -> 5.wav, "." -> point.wav). */
static void digit_clip_name(char ch, char *out, size_t len)
{
    if (ch == '.') snprintf(out, len, "point.wav");
    else           snprintf(out, len, "%c.wav", ch);
}

/* Digit readback: say the digit just dialled. A clip already playing (the
 * last digit) is cut short; with no digit clips on the board, or no memory to
 * play one, it's the touch-tone burst it used to be. */
static void readback_digit(int line, char ch)
{
    char name[16];
    digit_clip_name(ch, name, sizeof(name));
    player_stop_and_wait(line, 100);
    if (player_play(line, name, NULL, NULL) == ESP_OK) s_line[line].rb_clip = true;
    else audio_tx_dtmf(line, ch, 120);
}

/* Pi, 3.1415...: dial 314. The leading 3, "point", then 100 decimals. */
static const char PI_DIGITS[] =
    "3."
    "1415926535" "8979323846" "2643383279" "5028841971" "6939937510"
    "5820974944" "5923078164" "0628620899" "8628034825" "3421170679";
_Static_assert(sizeof(PI_DIGITS) - 1 == 102, "pi: 3. plus 100 decimals");

/* Pause after the clip just played: a breath between groups of 5 and 10. */
static int64_t seq_gap_us(const char *seq, size_t played)
{
    if (played <= 2) return 20000;                 /* "3", "point", then straight on */
    size_t decimals = played - 2;
    if (decimals % 10 == 0) return 500000;
    if (decimals % 5 == 0)  return 250000;
    (void)seq;
    return 20000;
}

/* Logs every dial code whose audio file isn't on the board (the web UI shows
 * the same thing next to each code). Codes are kept either way. */
void telephony_check_clip_files(void)
{
    /* ~2.6 KB: on the heap, not app_main's stack. */
    dialplan_clip_entry_t *clips = malloc(DIALPLAN_MAX_CLIP_ENTRIES * sizeof(*clips));
    if (!clips) return;
    size_t n = dialplan_list_clip_entries(clips, DIALPLAN_MAX_CLIP_ENTRIES);
    for (size_t i = 0; i < n; i++) {
        char alt[STORAGE_MAX_NAME];
        storage_reader_t r;
        size_t len = strlen(clips[i].filename);
        bool ok = storage_read_open(clips[i].filename, &r) == ESP_OK;
        if (!ok && len >= 5 && len < STORAGE_MAX_NAME) {
            memcpy(alt, clips[i].filename, len + 1);
            if (!strcasecmp(alt + len - 4, ".mp3"))      memcpy(alt + len - 4, ".wav", 4);
            else if (!strcasecmp(alt + len - 4, ".wav")) memcpy(alt + len - 4, ".mp3", 4);
            else alt[0] = '\0';
            ok = alt[0] && storage_read_open(alt, &r) == ESP_OK;
        }
        if (ok) storage_read_close(&r);
        else ESP_LOGW(TAG, "dial code %s: audio file %s is not on this board", clips[i].code, clips[i].filename);
    }
    free(clips);
}

/* ---- dial action dispatch ---- */
/* ---- timer (dial 852) ---------------------------------------------------- */
#define TIMER_FIRST_DIGIT_WAIT_US  (10LL * 1000000)  /* after the prompt, for the first digit */
#define TIMER_SECOND_DIGIT_WAIT_MS 4000              /* wait this long for a second digit (not the 15 s dial-plan timeout);
                                                        a rotary 0 takes about 3 s to wind and pulse back */
#define TIMER_LAST_DIGIT_WAIT_MS   1000              /* timer and alarm: after the second digit, before the timer is set and dial tone returns */
#define TIMER_QUIET_MS             30000             /* then silence (fast busy right after the beep sounded like a reject);
                                                        fast busy only if the handset is still up after this */
#define TIMER_RING_ROUNDS          4                 /* rings before it gives up */
#define TIMER_RING_PAUSE_US        (18LL * 1000000)  /* between the end of one ring pattern and the next */

/* The minutes are in. 0 cancels a running timer at once. Anything else is held
 * until the call ends: the countdown starts when the caller hangs up, or
 * `grace_ms` after the last digit, when the line gives dial tone back (the tick
 * loop does that; see timer_tick()). */
static void timer_start(int line);
static void timer_finish(int line);
static void timer_accept(int line, int grace_ms)
{
    int minutes = atoi(s_line[line].timer_digits);
    s_line[line].timer_n = 0;
    s_line[line].timer_accepted = true;
    s_line[line].timer_minutes = minutes;
    s_line[line].timer_hangup_us = esp_timer_get_time() + (int64_t)grace_ms * 1000;
    if (minutes <= 0) {
        bool had = s_line[line].timer_end_us != 0;
        s_line[line].timer_end_us = 0;
        s_line[line].timer_rounds = 0;
        s_line[line].timer_ringing = false;
        activity_log(had ? "Line %d: timer cancelled" : "Line %d: no timer to cancel", line + 1);
    }
    if (grace_ms <= 0) timer_finish(line);   /* nothing left to wait for */
}

/* The call is over: start counting. */
static void timer_start(int line)
{
    s_line[line].timer_accepted = false;
    int minutes = s_line[line].timer_minutes;
    if (minutes <= 0) return;
    s_line[line].timer_end_us = esp_timer_get_time() + (int64_t)minutes * 60 * 1000000;
    s_line[line].timer_rounds = 0;
    s_line[line].timer_ringing = false;
    activity_log("Line %d: timer set for %d minute%s", line + 1, minutes, minutes == 1 ? "" : "s");
}

/* The timer is set: back to dial tone, no confirmation tones. */
static void timer_finish(int line)
{
    timer_start(line);
    audio_tx_silence(line);
    enter_dialtone(line);
}

/* The caller hung up while entering or just after: use what was dialled. */
static void timer_hung_up(int line)
{
    if (s_line[line].entry_alarm) {   /* an alarm is set the moment it is accepted: nothing to finish */
        s_line[line].timer_accepted = false;
        s_line[line].timer_n = 0;
        return;
    }
    if (!s_line[line].timer_accepted) {
        if (s_line[line].timer_n < 1) return;
        s_line[line].timer_minutes = atoi(s_line[line].timer_digits);
        s_line[line].timer_n = 0;
        if (s_line[line].timer_minutes <= 0) {   /* 0 = cancel */
            s_line[line].timer_end_us = 0;
            s_line[line].timer_rounds = 0;
            s_line[line].timer_ringing = false;
            activity_log("Line %d: timer cancelled", line + 1);
            return;
        }
    }
    timer_start(line);
}

/* ---- messages (dial 674) -------------------------------------------------
 * Plays the stored voicemail_* files oldest first (their names carry the time).
 * After each, a menu clip says: 1 plays it again, 3 deletes it, 5 goes on to the
 * next. The keys also work while a message plays. Deleting or skipping says
 * "Next message." and plays the next one. Nothing left: "You have no new messages." */
#define MSG_KEY_WAIT_US (15LL * 1000000)   /* after the menu, before dial tone returns */
enum { MSG_STAGE_MSG, MSG_STAGE_MENU, MSG_STAGE_NEXT, MSG_STAGE_END };

/* The oldest message after `after` ("" = from the start). `more` says another follows it. */
static bool msg_find(const char *after, char *best, size_t cap, bool *more)
{
    enum { MAXL = 96 };
    storage_entry_t *l = malloc(MAXL * sizeof(*l));
    if (!l) return false;
    size_t n = storage_list(l, MAXL), count = 0;
    best[0] = '\0';
    for (size_t i = 0; i < n; i++) {
        const char *nm = l[i].name;
        if (strncmp(nm, "voicemail_", 10) != 0 || strcmp(nm, after) <= 0) continue;
        count++;
        if (!best[0] || strcmp(nm, best) < 0) strlcpy(best, nm, cap);
    }
    free(l);
    if (more) *more = count > 1;
    return count > 0;
}

static void msg_say_none(int line)
{
    s_line[line].msg_stage = MSG_STAGE_END;
    audio_tx_silence(line);
    if (player_play(line, MSG_NONE_NAME, clip_done_cb, NULL) == ESP_OK) {
        s_line[line].state = TEL_PLAYING;
    } else {
        s_line[line].msg_active = false;
        play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
    }
}

static void msg_play_cur(int line)
{
    s_line[line].msg_stage = MSG_STAGE_MSG;
    s_line[line].tone_return_us = 0;
    audio_tx_silence(line);
    for (int tries = 0; tries < 96; tries++) {
        if (player_play(line, s_line[line].msg_cur, clip_done_cb, NULL) == ESP_OK) {
            s_line[line].state = TEL_PLAYING;
            activity_log("Line %d: playing message %s", line + 1, s_line[line].msg_cur);
            return;
        }
        ESP_LOGW(TAG, "line %d: can't play message %s", line, s_line[line].msg_cur);
        char nxt[STORAGE_MAX_NAME];
        if (!msg_find(s_line[line].msg_cur, nxt, sizeof(nxt), NULL)) {
            msg_say_none(line);
            return;
        }
        strlcpy(s_line[line].msg_cur, nxt, sizeof(s_line[line].msg_cur));
    }
    msg_say_none(line);
}

/* Moves on to the message after msg_cur: "Next message." first when `announce`,
 * or says there are no more. */
static void msg_next(int line, bool announce)
{
    char nxt[STORAGE_MAX_NAME];
    if (!msg_find(s_line[line].msg_cur, nxt, sizeof(nxt), NULL)) {
        msg_say_none(line);
        return;
    }
    strlcpy(s_line[line].msg_cur, nxt, sizeof(s_line[line].msg_cur));
    if (announce) {
        s_line[line].msg_stage = MSG_STAGE_NEXT;
        s_line[line].tone_return_us = 0;
        audio_tx_silence(line);
        if (player_play_now(line, MSG_NEXT_NAME, clip_done_cb, NULL) == ESP_OK) {
            s_line[line].state = TEL_PLAYING;
            return;
        }
    }
    msg_play_cur(line);
}

static void msg_start(int line)
{
    s_line[line].msg_active = true;
    s_line[line].msg_cur[0] = '\0';
    telephony_messages_seen();
    activity_log("Line %d: answering machine messages", line + 1);
    msg_next(line, false);
}

/* The message ended: say what the keys do, then wait for one. */
static void msg_clip_done(int line)
{
    if (s_line[line].msg_stage == MSG_STAGE_NEXT) {   /* "Next message." is over: the message itself */
        msg_play_cur(line);
        return;
    }
    if (s_line[line].msg_stage == MSG_STAGE_MSG) {
        char nxt[STORAGE_MAX_NAME];
        bool has_next = msg_find(s_line[line].msg_cur, nxt, sizeof(nxt), NULL);
        s_line[line].msg_stage = MSG_STAGE_MENU;
        if (player_play(line, has_next ? MSG_MENU_NAME : MSG_MENU_LAST_NAME, clip_done_cb, NULL) == ESP_OK) return;
    }
    /* The menu is over (or missing): wait for a key, then dial tone. */
    s_line[line].tone_return_us = esp_timer_get_time() + MSG_KEY_WAIT_US;
    s_line[line].tone_return_state = TEL_DIALTONE;
}

static void msg_key(int line, char ch)
{
    if (s_line[line].msg_stage == MSG_STAGE_END || s_line[line].msg_stage == MSG_STAGE_NEXT) return;
    if (ch != '1' && ch != '3' && ch != '5') return;
    player_stop_and_wait(line, 300);
    s_line[line].tone_return_us = 0;
    if (ch == '1') {
        msg_play_cur(line);
    } else {
        if (ch == '3') {
            storage_delete(s_line[line].msg_cur);
            activity_log("Line %d: deleted message %s", line + 1, s_line[line].msg_cur);
        }
        msg_next(line, true);
    }
}

/* ---- alarm (dial 256) ------------------------------------------------------
 * Four digits, hhmm on a 24 hour clock, local time; "99" cancels. The time is
 * set as soon as it's accepted (it is an absolute time, so there's nothing to
 * wait for) and kept in flash, so it survives a restart. It rings once, at the
 * next hh:mm. The ring is longer and lasts longer than the timer's, and the
 * message that follows is the alarm's own. */
#define ALARM_RING_ROUNDS  8
#define ALARM_RING_PAUSE_US (17LL * 1000000)   /* between the end of one ring pattern and the next */
#define ALARM_LATE_S       600     /* rings if the board was off at the time, up to this late */
#define ALARM_NVS_NS       "telalarm"

static bool clock_is_set(void) { return time(NULL) > 1700000000; }

static void alarm_save(int line)
{
    nvs_handle_t h;
    if (nvs_open(ALARM_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i64(h, line ? "a1" : "a0", (int64_t)s_line[line].alarm_at);
    nvs_commit(h);
    nvs_close(h);
}

time_t telephony_alarm_get(int line)
{
    return (line >= 0 && line < NLINES) ? s_line[line].alarm_at : 0;
}

/* The caller finished dialling (or "99"): set or cancel, then confirm and hang up on them like the timer. */
static void alarm_accept(int line)
{
    char *d = s_line[line].timer_digits;
    s_line[line].timer_n = 0;
    if (d[0] == '9' && d[1] == '9') {
        bool had = s_line[line].alarm_at != 0;
        s_line[line].alarm_at = 0;
        s_line[line].alarm_ringing = false;
        s_line[line].alarm_rounds = 0;
        alarm_save(line);
        activity_log(had ? "Line %d: alarm cancelled" : "Line %d: no alarm to cancel", line + 1);
    } else {
        int hh = (d[0] - '0') * 10 + (d[1] - '0'), mm = (d[2] - '0') * 10 + (d[3] - '0');
        if (hh > 23 || mm > 59 || !clock_is_set()) {
            activity_log(hh > 23 || mm > 59 ? "Line %d: alarm: %02d%02d isn't a time on a 24 hour clock"
                                            : "Line %d: alarm: the clock isn't set yet (needs Wi-Fi once)", line + 1,
                         hh, mm);
            play_transient(line, TONE_REORDER, 1500, TEL_REORDER, TEL_DIALTONE);
            return;
        }
        time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        lt.tm_hour = hh; lt.tm_min = mm; lt.tm_sec = 0; lt.tm_isdst = -1;
        time_t at = mktime(&lt);
        bool tomorrow = at <= now;
        if (tomorrow) { lt.tm_mday++; lt.tm_isdst = -1; at = mktime(&lt); }
        s_line[line].alarm_at = at;
        s_line[line].alarm_ringing = false;
        s_line[line].alarm_rounds = 0;
        alarm_save(line);
        activity_log("Line %d: alarm set for %02d:%02d %s", line + 1, hh, mm, tomorrow ? "tomorrow" : "today");
    }
    /* Like the timer: dial tone returns 1 s after the last digit (timer_tick()). */
    s_line[line].timer_accepted = true;
    s_line[line].timer_hangup_us = esp_timer_get_time() + (int64_t)TIMER_LAST_DIGIT_WAIT_MS * 1000;
}

static void alarm_digit(int line, char ch)
{
    if (s_line[line].timer_accepted || ch < '0' || ch > '9') return;
    if (s_line[line].timer_n == 0) {
        player_stop(line);
        audio_tx_silence(line);
    }
    if (s_line[line].timer_n < 4) {
        s_line[line].timer_digits[s_line[line].timer_n++] = ch;
        s_line[line].timer_digits[s_line[line].timer_n] = '\0';
    }
    s_line[line].last_digit_us = esp_timer_get_time();
    s_line[line].timer_wait_until_us = esp_timer_get_time() + 10LL * 1000000;   /* the next digit */
    if (s_line[line].timer_n == 2 && !strncmp(s_line[line].timer_digits, "99", 2)) alarm_accept(line);
    else if (s_line[line].timer_n >= 4) alarm_accept(line);
}

static void alarm_tick(int line, int64_t now)
{
    if (s_line[line].alarm_announce && s_line[line].state == TEL_DIALTONE) {
        s_line[line].alarm_announce = false;
        audio_tx_silence(line);
        if (player_play(line, ALARM_DONE_NAME, clip_done_cb, NULL) == ESP_OK) {
            s_line[line].state = TEL_PLAYING;
        } else {
            play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
        }
        return;
    }
    if (!s_line[line].alarm_at || !clock_is_set()) return;
    time_t wall = time(NULL);
    if (wall < s_line[line].alarm_at) return;
    if (!s_line[line].alarm_ringing && wall - s_line[line].alarm_at > ALARM_LATE_S) {
        activity_log("Line %d: the alarm time passed while the board was off", line + 1);
        s_line[line].alarm_at = 0;
        alarm_save(line);
        return;
    }
    tel_state_t st = s_line[line].state;
    if (st == TEL_IDLE && !line_offhook(line)) {
        if (!s_line[line].alarm_ringing) {
            s_line[line].alarm_ringing = true;
            s_line[line].alarm_rounds = ALARM_RING_ROUNDS;
            s_line[line].alarm_next_us = now;
            activity_log("Line %d: alarm%s", line + 1,
                         board_quiet_hours_active() && !board_alarm_quiet_override_get() ? " (quiet hours: not ringing)" : "");
            webhook_eventf("alarm", line, "ring");
        }
        if (now >= s_line[line].alarm_next_us) {
            if (s_line[line].alarm_rounds == 0) {
                s_line[line].alarm_at = 0;   /* nobody answered: give up */
                s_line[line].alarm_ringing = false;
                alarm_save(line);
            } else {
                /* Silent in quiet hours unless the alarm is set to override them; the
                 * message still plays on pickup either way. */
                board_ring_pattern_t p = board_ring_pattern_get(BOARD_RING_ALARM);
                telephony_bell_pattern(line, p, !board_alarm_quiet_override_get());
                s_line[line].alarm_next_us = now + (int64_t)telephony_ring_pattern_ms(p) * 1000 + ALARM_RING_PAUSE_US;
                s_line[line].alarm_rounds--;
            }
        }
    } else if (st == TEL_DIALTONE) {
        bool was_ringing = s_line[line].alarm_ringing;
        s_line[line].alarm_at = 0;
        s_line[line].alarm_ringing = false;
        s_line[line].alarm_rounds = 0;
        alarm_save(line);
        if (!was_ringing) {
            activity_log("Line %d: alarm", line + 1);
            webhook_eventf("alarm", line, "ring");
        }
        s_line[line].alarm_announce = true;
    }
}

static void timer_digit(int line, char ch)
{
    if (s_line[line].entry_alarm) { alarm_digit(line, ch); return; }
    if (s_line[line].timer_accepted) return;   /* already have the minutes */
    if (ch == '#' && s_line[line].timer_n >= 1) { timer_accept(line, 0); return; }   /* touch-tone "enter" */
    if (ch < '0' || ch > '9') return;
    if (s_line[line].timer_n == 0) {
        player_stop(line);   /* dialled over the prompt: no need to hear the rest */
        audio_tx_silence(line);
    }
    if (s_line[line].timer_n < 2) {
        s_line[line].timer_digits[s_line[line].timer_n++] = ch;
        s_line[line].timer_digits[s_line[line].timer_n] = '\0';
    }
    s_line[line].last_digit_us = esp_timer_get_time();
    if (s_line[line].timer_n >= 2) timer_accept(line, TIMER_LAST_DIGIT_WAIT_MS);
}

/* Called every tick for `line`: waits for digits while asking, and rings when
 * a running timer is up. */
static void timer_tick(int line, int64_t now)
{
    if (s_line[line].timer_announce && s_line[line].state == TEL_DIALTONE) {
        s_line[line].timer_announce = false;
        audio_tx_silence(line);
        if (player_play(line, TIMER_DONE_NAME, clip_done_cb, NULL) == ESP_OK) {
            s_line[line].state = TEL_PLAYING;
        } else {
            play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
        }
        return;
    }
    if (s_line[line].state == TEL_TIMER_ENTRY) {
        if (s_line[line].timer_accepted) {
            if (now >= s_line[line].timer_hangup_us) {
                if (!s_line[line].entry_alarm) {
                    /* Timer: the minutes are in and nobody hung up: set it, back to dial tone. */
                    timer_finish(line);
                } else {
                    /* Alarm: already set; back to dial tone. */
                    s_line[line].timer_accepted = false;
                    audio_tx_silence(line);
                    enter_dialtone(line);
                }
            }
        } else if (s_line[line].entry_alarm) {
            if (s_line[line].timer_wait_until_us && now >= s_line[line].timer_wait_until_us) {
                s_line[line].timer_wait_until_us = 0;
                s_line[line].timer_n = 0;
                activity_log("Line %d: alarm: no time entered", line + 1);
                play_transient(line, TONE_REORDER, 1500, TEL_REORDER, TEL_DIALTONE);
            }
        } else if (s_line[line].timer_n == 1 && !ag1170_is_counting_digit(line) &&
            (now - s_line[line].last_digit_us) / 1000 >= TIMER_SECOND_DIGIT_WAIT_MS) {
            /* One digit is enough (1-9 minutes) once the wait has passed and the
             * dial isn't pulsing out a second one. */
            timer_accept(line, 0);
        } else if (s_line[line].timer_n == 0 && s_line[line].timer_wait_until_us &&
                   now >= s_line[line].timer_wait_until_us) {
            s_line[line].timer_wait_until_us = 0;
            activity_log("Line %d: timer: no minutes entered", line + 1);
            play_transient(line, TONE_REORDER, 1500, TEL_REORDER, TEL_DIALTONE);
        }
        return;
    }
    if (!s_line[line].timer_end_us || now < s_line[line].timer_end_us) return;
    tel_state_t st = s_line[line].state;
    if (st == TEL_IDLE && !line_offhook(line)) {
        /* On-hook: ring the bell a few times, until someone picks up. The
         * timer stays set through the last round, so answering the last ring
         * still hears the message. */
        if (!s_line[line].timer_ringing) {
            s_line[line].timer_ringing = true;
            s_line[line].timer_rounds = TIMER_RING_ROUNDS;
            s_line[line].timer_next_us = now;
            activity_log("Line %d: timer is up%s", line + 1, board_quiet_hours_active() ? " (quiet hours: not ringing)" : "");
            webhook_eventf("timer", line, "done");
        }
        if (now >= s_line[line].timer_next_us) {
            if (s_line[line].timer_rounds == 0) {
                s_line[line].timer_end_us = 0;   /* nobody answered: give up */
                s_line[line].timer_ringing = false;
            } else {
                board_ring_pattern_t p = board_ring_pattern_get(BOARD_RING_TIMER);
                telephony_bell_pattern(line, p, true);   /* silent in quiet hours: the message still plays on pickup */
                s_line[line].timer_next_us = now + (int64_t)telephony_ring_pattern_ms(p) * 1000 + TIMER_RING_PAUSE_US;
                s_line[line].timer_rounds--;
            }
        }
    } else if (st == TEL_DIALTONE) {
        /* Handset is up and idle: the message (or a beep), once. */
        bool was_ringing = s_line[line].timer_ringing;
        s_line[line].timer_end_us = 0;
        s_line[line].timer_rounds = 0;
        s_line[line].timer_ringing = false;
        if (!was_ringing) {
            activity_log("Line %d: timer is up", line + 1);
            webhook_eventf("timer", line, "done");
        }
        s_line[line].timer_announce = true;   /* spoken message (or a beep if there isn't one) */
    }
    /* Any other state (dialling, on a call, ...): try again next tick. */
}

/* ---- ring-back (811, scavenger hunt) ---------------------------------- */

#define CBK_RING_PAUSE_US  (15LL * 1000000)

static portMUX_TYPE s_cbk_lock = portMUX_INITIALIZER_UNLOCKED;
static struct { bool set; char clip[STORAGE_MAX_NAME]; int delay_s; bool repeat; int rings; int step; } s_cbk_req[NLINES];

#define REPEAT_WAIT_US (5LL * 1000000)   /* after a hunt clue: how long a 2 still repeats it */

/* ---- a scavenger hunt question: the phone listens for its answer ---- */

#define HQ_IDLE_US    (15LL * 1000000)   /* no digit this long: ask again (twice, then dial tone) */

static void hq_ask(int line)
{
    line_t *L = &s_line[line];
    L->hq_len = 0;
    L->hq_buf[0] = '\0';
    audio_tx_silence(line);
    if (play_clip_any_ext(line, L->hq_clip) == ESP_OK) {
        L->state = TEL_PLAYING;
        L->hq_stage = 1;
    } else {
        L->hq_stage = 2;   /* no audio: just listen */
        L->hq_last_us = esp_timer_get_time();
    }
}

/* Step `step`'s question has just started playing (clip): listen for its answer afterwards. */
static void hq_begin(int line, int step, const char *clip, int answer_len)
{
    line_t *L = &s_line[line];
    L->hq_step = (uint8_t)(step + 1);
    L->hq_want = (uint8_t)(answer_len > 0 && answer_len < (int)sizeof(L->hq_buf) ? answer_len : sizeof(L->hq_buf) - 1);
    L->hq_len = 0;
    L->hq_buf[0] = '\0';
    L->hq_idle = 0;
    L->hq_stage = 1;
    L->rep_stage = 0;
    snprintf(L->hq_clip, sizeof(L->hq_clip), "%s", clip);
}

static void rep_begin(int line, const char *clip);

/* Plays a hunt step's clip (hunt_dialed(), hunt_follow()): its question, the
 * repeat offer, or the step that follows it in this call. */
static void hunt_start(int line, const hunt_play_t *hp)
{
    line_t *L = &s_line[line];
    hunt_play_t cur = *hp;
    for (int hops = 0; hops < HUNT_CLUES_MAX; hops++) {
        L->hq_next = cur.next >= 0 ? (uint8_t)(cur.next + 1) : 0;
        if (cur.clip[0] && play_clip_any_ext(line, cur.clip) == ESP_OK) {
            L->state = TEL_PLAYING;
            if (cur.question >= 0) hq_begin(line, cur.question, cur.clip, cur.answer_len);
            else if (cur.repeat && !L->hq_next) rep_begin(line, cur.clip);
            hunt_play_ring(&cur);
            return;
        }
        hunt_play_ring(&cur);
        if (!L->hq_next) {
            /* No audio for it yet: a short confirm tone. */
            play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
            return;
        }
        int next = L->hq_next - 1;   /* nothing to say: straight on */
        L->hq_next = 0;
        hunt_follow(next, &cur);
        if (!cur.clip[0]) {
            play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
            return;
        }
    }
    play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
}

static void hq_check(int line)
{
    line_t *L = &s_line[line];
    hunt_play_t hp;
    hunt_answer((int)L->hq_step - 1, L->hq_buf, &hp);
    L->hq_len = 0;
    L->hq_buf[0] = '\0';
    player_stop_and_wait(line, 150);
    audio_tx_silence(line);
    if (hp.wrong) {
        /* The wrong-answer message, then the question again (straight away if there's no message). */
        if (hp.clip[0] && play_clip_any_ext(line, hp.clip) == ESP_OK) { L->state = TEL_PLAYING; L->hq_stage = 3; }
        else hq_ask(line);
        return;
    }
    L->hq_stage = 0;
    if (hp.clip[0] && play_clip_any_ext(line, hp.clip) == ESP_OK) {
        L->state = TEL_PLAYING;
        L->hq_stage = 4;
        L->hq_next = hp.next >= 0 ? (uint8_t)(hp.next + 1) : 0;
        hunt_play_ring(&hp);
    } else if (hp.next >= 0) {   /* no "when right" audio: the next step at once */
        hunt_play_t nx;
        hunt_follow(hp.next, &nx);
        hunt_play_ring(&hp);
        hunt_start(line, &nx);
    } else {
        play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
        hunt_play_ring(&hp);
    }
}

static void hq_digit(int line, char ch)
{
    line_t *L = &s_line[line];
    if (L->hq_stage == 1) {   /* answering while it's still being asked */
        player_stop_and_wait(line, 150);
        audio_tx_silence(line);
        L->hq_stage = 2;
    }
    if (L->hq_stage != 2) return;
    L->hq_last_us = esp_timer_get_time();
    if (ch == '#') { if (L->hq_len) hq_check(line); return; }
    if (ch < '0' || ch > '9') return;
    if (L->hq_len < sizeof(L->hq_buf) - 1) { L->hq_buf[L->hq_len++] = ch; L->hq_buf[L->hq_len] = '\0'; }
    if (L->hq_len >= L->hq_want) hq_check(line);
}

static void hq_tick(int line, int64_t now)
{
    line_t *L = &s_line[line];
    if (L->hq_stage != 2) return;
    if (L->hq_len && now - L->hq_last_us >= (int64_t)board_number_pause_get() * 1000000) {
        hq_check(line);
    } else if (!L->hq_len && now - L->hq_last_us >= HQ_IDLE_US) {
        if (++L->hq_idle <= 2) hq_ask(line);
        else { L->hq_stage = 0; enter_dialtone(line); }
    }
}

/* A hunt clue starts playing: offer its repeat when it ends. */
static void rep_begin(int line, const char *clip)
{
    snprintf(s_line[line].rep_clip, sizeof(s_line[line].rep_clip), "%s", clip);
    s_line[line].rep_stage = 1;
}

static void cbk_schedule(int line, const char *clip, int delay_s, int rounds)
{
    line_t *L = &s_line[line];
    L->cbk_repeat = false;
    L->cbk_step = 0;
    snprintf(L->cbk_clip, sizeof(L->cbk_clip), "%s", clip ? clip : "");
    L->cbk_delay_us = (int64_t)delay_s * 1000000;
    L->cbk_ringing = false;
    L->cbk_announce = false;
    L->cbk_max_rounds = (uint8_t)rounds;
    if (line_offhook(line)) {
        L->cbk_wait_onhook = true;
        L->cbk_due_us = 0;
    } else {
        L->cbk_wait_onhook = false;
        L->cbk_due_us = esp_timer_get_time() + L->cbk_delay_us;
    }
}

void telephony_ring_clip(int line, const char *clip, int delay_s, bool repeat, int rings, int step)
{
    if (line < 0 || line >= NLINES) return;
    portENTER_CRITICAL(&s_cbk_lock);
    s_cbk_req[line].set = true;
    s_cbk_req[line].repeat = repeat;
    s_cbk_req[line].rings = rings;
    s_cbk_req[line].step = step;
    snprintf(s_cbk_req[line].clip, sizeof(s_cbk_req[line].clip), "%s", clip ? clip : "");
    s_cbk_req[line].delay_s = delay_s;
    portEXIT_CRITICAL(&s_cbk_lock);
}

bool telephony_lines_free(void)
{
    int n = board_hw_config_get().num_lines;
    for (int l = 0; l < n && l < NLINES; l++)
        if (s_line[l].state != TEL_IDLE && s_line[l].state != TEL_OFFHOOK_ALERT) return false;
    return true;
}

bool telephony_in_use(void) { return !telephony_lines_free(); }

/* Something due long ago that still hasn't rung (the handset was left off hook) isn't worth waiting for. */
static bool still_pending(int64_t due_us, int64_t now)
{
    return due_us && now < due_us + 3600LL * 1000000;
}

bool telephony_restart_ok(void)
{
    if (!telephony_lines_free()) return false;
    int64_t now = esp_timer_get_time();
    int n = board_hw_config_get().num_lines;
    for (int l = 0; l < n && l < NLINES; l++) {
        if (still_pending(s_line[l].timer_end_us, now) || still_pending(s_line[l].cbk_due_us, now)) return false;
        if (s_cbk_req[l].set) return false;
    }
    return true;
}

static void cbk_tick(int line, int64_t now)
{
    line_t *L = &s_line[line];
    hq_tick(line, now);
    bool req = false, repeat = false;
    char clip[STORAGE_MAX_NAME];
    int delay = 0, rings = 6, step = -1;
    portENTER_CRITICAL(&s_cbk_lock);
    if (s_cbk_req[line].set) {
        req = true;
        s_cbk_req[line].set = false;
        memcpy(clip, s_cbk_req[line].clip, sizeof(clip));
        delay = s_cbk_req[line].delay_s;
        repeat = s_cbk_req[line].repeat;
        rings = s_cbk_req[line].rings > 0 ? s_cbk_req[line].rings : 6;
        step = s_cbk_req[line].step;
    }
    portEXIT_CRITICAL(&s_cbk_lock);
    if (req) {
        cbk_schedule(line, clip, delay, rings);
        L->cbk_repeat = repeat;
        L->cbk_step = step >= 0 && step < 255 ? (uint8_t)(step + 1) : 0;
    }

    /* A hunt clue ended a while ago and no 2 came: dial tone. */
    if (L->rep_stage == 2 && now >= L->rep_until_us) {
        L->rep_stage = 0;
        if (L->state == TEL_PLAYING) enter_dialtone(line);
    }

    if (L->cbk_announce && L->state == TEL_DIALTONE) {
        L->cbk_announce = false;
        audio_tx_silence(line);
        if (play_clip_any_ext(line, L->cbk_clip) == ESP_OK) {
            L->state = TEL_PLAYING;
            activity_log("Line %d: answered the ring: played %s", line + 1, L->cbk_clip);
            int step = (int)L->cbk_step - 1;
            L->cbk_step = 0;
            hunt_play_t hp = { .question = -1, .next = -1 };
            if (step >= 0) hunt_ring_answered(step, &hp);   /* the hunt carries on: its question, or the next step */
            L->hq_next = hp.next >= 0 ? (uint8_t)(hp.next + 1) : 0;
            if (hp.question >= 0) hq_begin(line, hp.question, L->cbk_clip, hp.answer_len);
            else if (L->cbk_repeat && !L->hq_next) rep_begin(line, L->cbk_clip);
            if (step >= 0) hunt_play_ring(&hp);
        } else {
            play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
        }
        return;
    }
    if (!L->cbk_due_us || now < L->cbk_due_us) return;
    if (L->state == TEL_IDLE && !line_offhook(line)) {
        if (!L->cbk_ringing) {
            L->cbk_ringing = true;
            L->cbk_rounds = L->cbk_max_rounds;
            L->cbk_next_us = now;
            activity_log("Line %d: ringing back", line + 1);
        }
        if (now >= L->cbk_next_us) {
            if (L->cbk_rounds == 0) {
                L->cbk_due_us = 0;
                L->cbk_ringing = false;
                activity_log("Line %d: ring-back not answered", line + 1);
            } else {
                board_ring_pattern_t p = board_ring_pattern_get(BOARD_RING_TIMER);
                telephony_bell_pattern(line, p, false);
                L->cbk_next_us = now + (int64_t)telephony_ring_pattern_ms(p) * 1000 + CBK_RING_PAUSE_US;
                L->cbk_rounds--;
            }
        }
    } else if (L->state == TEL_DIALTONE && !L->cbk_ringing) {
        /* Someone already has the handset up and idle: no need to ring. */
        L->cbk_due_us = 0;
        L->cbk_announce = L->cbk_clip[0] != '\0';
    }
    /* Any other state: try again next tick. */
}

/* ---- Wi-Fi setup (888) ---- */

static void wifi_setup_go(int line)
{
    s_line[line].wifi_setup = false;
    activity_log("Line %d: dialled Wi-Fi setup: restarting as the setup network", line + 1);
    wifi_request_setup_ap();
    vTaskDelay(pdMS_TO_TICKS(300));   /* let NVS and the log flush */
    esp_restart();
}

/* ---- 744: Wi-Fi signal meter ----
 * A short beep twice a second whose pitch follows the signal: 300 Hz at
 * -90 dBm up to 1500 Hz at -40 dBm and above (24 Hz per dB, so a 3 dB
 * change is easy to hear). Not connected: a low double buzz. The radio's
 * own reading is averaged, so it settles a second or two after a move.
 * Costs no RAM beyond three fields per line; the beep reuses the DTMF burst. */
#define SIG_METER_PERIOD_US 500000
#define SIG_METER_BEEP_MS   120
#define SIG_METER_MAX_US    (10LL * 60 * 1000000)   /* back to dial tone after 10 minutes */
#define CLOCK_MAX_US        (10LL * 60 * 1000000)   /* the speaking clock plays ten minutes, then the off-hook tone */

static void sig_meter_beep(int line)
{
    int rssi = wifi_rssi();
    if (rssi >= 0) {   /* not connected */
        audio_tx_burst(line, 150.0f, 160.0f, 0.5f, 300);
        return;
    }
    if (rssi < -90) rssi = -90;
    if (rssi > -40) rssi = -40;
    float hz = 300.0f + (float)(rssi + 90) * 24.0f;
    audio_tx_burst(line, hz, 0.0f, 0.5f, SIG_METER_BEEP_MS);
}

#define WEATHER_WAIT_US (5 * 1000000LL)   /* 1212 without a forecast: wait this long for one, then say there's none */

static void weather_report(int line)
{
    if (weather_play(line, clip_done_cb, NULL) == ESP_OK) {
        s_line[line].state = TEL_PLAYING;
        activity_log("Line %d: weather report", line + 1);
    } else {
        ESP_LOGW(TAG, "line %d: weather report: no voice pack", line);
        play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
    }
}

static void handle_action(int line, const dialplan_action_t *a)
{
    /* Every code, before it runs: Home Assistant automations key on the
     * digits (webhook.h), whatever the code does on the board. */
    if (a->kind != ACT_NONE)
        webhook_event(a->kind == ACT_WRONG_NUMBER ? "wrong_number" : "dial", line,
                      s_line[line].coll.buf);
    if (a->kind != ACT_NONE && a->kind != ACT_WRONG_NUMBER)   /* a wrong number logs itself */
        ESP_LOGI(TAG, "line %d: dialed '%s'", line, s_line[line].coll.buf);
    /* A spoken digit may still be playing (readback); it mustn't block what's next. */
    if (a->kind != ACT_NONE && s_line[line].rb_clip) {
        player_stop_and_wait(line, 150);
        s_line[line].rb_clip = false;
    }
    /* Payphone: a call (or with "codes free" off, any code) waits for coins. */
    if (action_needs_coin(a, s_line[line].coll.buf) && coin_needed(line)) {
        payphone_cfg_t pc = payphone_cfg();
        payphone_logf(line, "dialed %s: needs %d c, credit %d c", s_line[line].coll.buf,
                      pc.price_cents, s_line[line].credit_cents);
        /* Kept, so the coins that pay for it dial it (coin_redial). */
        s_line[line].coin_act = *a;
        s_line[line].coin_coll = s_line[line].coll;
        enter_coin_wait(line);
        s_line[line].coin_held = true;
        return;
    }
    /* A paid code (weather, time, a clip...) is what "collected only if a board code was used" charges for. */
    if (payphone_on_line(line) && !action_is_call(a) && action_needs_coin(a, s_line[line].coll.buf)) {
        s_line[line].code_used = true;
    }
    if (action_is_call(a) && payphone_on_line(line) && payphone_cfg().coin_required) {
        payphone_cfg_t pc = payphone_cfg();
        s_line[line].credit_cents -= pc.price_cents;
        payphone_logf(line, "call to %s: %d c used, credit %d c", s_line[line].coll.buf,
                      pc.price_cents, s_line[line].credit_cents);
    }
    switch (a->kind) {
        case ACT_NONE:
            return;

        case ACT_PI_DIGITS:
            audio_tx_silence(line);
            s_line[line].seq = PI_DIGITS;
            s_line[line].seq_i = 0;
            s_line[line].seq_playing = false;
            s_line[line].seq_next_us = esp_timer_get_time() + 1000000;   /* a moment of quiet first */
            s_line[line].state = TEL_PLAYING;
            activity_log("Line %d: reading pi aloud", line + 1);
            break;

        case ACT_ALARM:
            audio_tx_silence(line);
            s_line[line].entry_alarm = true;
            s_line[line].timer_n = 0;
            s_line[line].timer_accepted = false;
            s_line[line].timer_digits[0] = '\0';
            s_line[line].timer_wait_until_us = esp_timer_get_time() + 30LL * 1000000;
            if (player_play(line, ALARM_PROMPT_NAME, clip_done_cb, NULL) == ESP_OK) {
                s_line[line].state = TEL_TIMER_ENTRY;
            } else {
                s_line[line].timer_wait_until_us = esp_timer_get_time() + TIMER_FIRST_DIGIT_WAIT_US;
                play_transient(line, TONE_ANSWERING_BEEP, 300, TEL_TIMER_ENTRY, TEL_TIMER_ENTRY);
            }
            break;

        case ACT_TIMER:
            audio_tx_silence(line);
            s_line[line].entry_alarm = false;
            s_line[line].timer_n = 0;
            s_line[line].timer_accepted = false;
            s_line[line].timer_digits[0] = '\0';
            s_line[line].timer_wait_until_us = esp_timer_get_time() + 30LL * 1000000;
            if (player_play(line, TIMER_PROMPT_NAME, clip_done_cb, NULL) == ESP_OK) {
                s_line[line].state = TEL_TIMER_ENTRY;
            } else {
                /* No prompt clip on this board: a short beep, then wait for the minutes. */
                s_line[line].timer_wait_until_us = esp_timer_get_time() + TIMER_FIRST_DIGIT_WAIT_US;
                play_transient(line, TONE_ANSWERING_BEEP, 300, TEL_TIMER_ENTRY, TEL_TIMER_ENTRY);
            }
            break;

        case ACT_MESSAGES:
            msg_start(line);
            break;

        case ACT_WEATHER:
            audio_tx_silence(line);
            if (weather_fetch_needed()) {
                /* None yet (a restart in quiet hours): usually here well within a second. */
                s_line[line].wx_until_us = esp_timer_get_time() + WEATHER_WAIT_US;
                s_line[line].state = TEL_PLAYING;
            } else {
                weather_report(line);
            }
            break;

        case ACT_SET_MODE:
            dialplan_apply_mode(line, (dialplan_mode_change_t)a->arg);
            play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
            break;

        case ACT_OPERATOR_HELP: {
            /* A two-line board's built-in prompt also mentions 321 (call the
             * other phone); an uploaded or generated operator.wav wins. */
            const char *op = "operator.wav";
            if (board_hw_config_get().num_lines >= 2 &&
                (!storage_has_own(op) || weather_pack_speaks(op))) op = "operator_2line.wav";
            esp_err_t pe = player_play(line, op, clip_done_cb, NULL);
            if (pe != ESP_OK && op[8] == '_') { op = "operator.wav"; pe = player_play(line, op, clip_done_cb, NULL); }
            if (pe == ESP_OK) {
                s_line[line].state = TEL_PLAYING;
                activity_log("Line %d: played %s", line + 1, op);
            } else {
                ESP_LOGI(TAG, "line %d: operator help (no operator.wav in storage yet)", line);
                play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
            }
            break;
        }

        case ACT_PLAY_CLIP: /* dial-code entry (Settings -> Dial Codes), a->filename set directly */
            if (play_clip_any_ext(line, a->filename) == ESP_OK) {
                s_line[line].state = TEL_PLAYING;
                activity_log("Line %d: played %s", line + 1, a->filename);
            } else {
                ESP_LOGI(TAG, "line %d: play '%s' (not in storage?)", line, a->filename);
                play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
            }
            break;

        case ACT_GPIO_OUT: {
            /* A pin dial code (Settings -> Dial Codes -> Pin outputs). a->arg
             * is the GPIO, a->arg2 the seconds high (0 = toggle). With no pin
             * it's a Home Assistant code: the "dial" event sent above is the
             * whole job, so just confirm. */
            if (a->arg == DIALPLAN_PIN_NONE) {
                activity_log("Line %d: dial code %s for Home Assistant", line + 1, s_line[line].coll.buf);
                play_transient(line, TONE_CONFIRM, 400, TEL_DIALTONE, TEL_DIALTONE);
                break;
            }
            esp_err_t pr = auxpins_pulse(a->arg, a->arg2);
            char pl[16];
            auxpins_label(a->arg, pl, sizeof(pl));
            if (pr == ESP_OK) {
                activity_log("Line %d: dial code -> %s %s", line + 1, pl,
                             a->arg2 ? "high" : "toggled");
                play_transient(line, TONE_CONFIRM, 400, TEL_DIALTONE, TEL_DIALTONE);
            } else {
                ESP_LOGW(TAG, "line %d: pin code for %s not run (%s)", line, pl,
                         esp_err_to_name(pr));
                play_transient(line, TONE_REORDER, 700, TEL_DIALTONE, TEL_DIALTONE);
            }
            break;
        }

        case ACT_RECORD_ARCHIVE: /* 211: prompt (if configured) -> beep -> record */
            s_line[line].rec_purpose = REC_ARCHIVE;
            if (player_play(line, RECORD_PROMPT_NAME, clip_done_cb, NULL) == ESP_OK) {
                s_line[line].state = TEL_PLAYING_RECORD_PROMPT;
            } else {
                /* No record_prompt.wav generated yet -- normal, silent
                 * fallback straight to the beep, not an error. */
                start_record_beep(line);
            }
            break;

        case ACT_RECORD_GREETING: /* 212: straight to beep -- no prompt clip,
                                    * dialing 212 on purpose already says
                                    * "record now," nothing to instruct. */
            s_line[line].rec_purpose = REC_GREETING;
            start_record_beep(line);
            break;


        case ACT_CALL_LINE:
            start_local_call(line, a->arg, (voice_effect_t)a->arg2);
            break;

        case ACT_VOIP_DIAL: {
            strncpy(s_line[line].last_number, a->number, sizeof(s_line[line].last_number) - 1);
            esp_err_t r = voip_dial_number(line, a->number);
            if (r == ESP_OK) {
                voip_progress_start(line);
                s_line[line].state = TEL_RINGBACK;
                s_line[line].peer = PEER_VOIP;
                activity_log("Line %d: dialing %s", line + 1, a->number);
            } else {
                ESP_LOGW(TAG, "line %d: VoIP dial %s -> %s (reorder)",
                         line, a->number, esp_err_to_name(r));
                play_persistent(line, TONE_REORDER, TEL_REORDER);
            }
            break;
        }

        case ACT_HOME_CALL: {
            /* Another board on this network (homecall.h): a direct SIP call,
             * then the same path as a VoIP call through a server. */
            strncpy(s_line[line].last_number, a->number, sizeof(s_line[line].last_number) - 1);
            char ip[16], name[32];
            esp_err_t r = homecall_lookup(a->number, ip, sizeof(ip), name, sizeof(name))
                              ? voip_dial_local(line, ip, a->number) : ESP_ERR_NOT_FOUND;
            if (r == ESP_OK) {
                voip_progress_start(line);
                s_line[line].state = TEL_RINGBACK;
                s_line[line].peer = PEER_VOIP;
                activity_log("Line %d: calling %s (%s), board to board", line + 1, a->number, name);
            } else {
                ESP_LOGW(TAG, "line %d: home call %s -> %s (reorder)", line, a->number, esp_err_to_name(r));
                activity_log(r == ESP_ERR_NOT_FOUND
                                 ? "Line %d: can't call %s: that board isn't on the network now"
                                 : !homecall_number(line)[0]
                                 ? "Line %d: can't call %s: give this line a board-to-board number first"
                                 : "Line %d: can't call %s right now", line + 1, a->number);
                play_persistent(line, TONE_REORDER, TEL_REORDER);
            }
            break;
        }

        case ACT_LOCAL_CALL: {
            /* A target from Settings -> VOIP -> Local call targets (localcall.h): a direct SIP call to an address
             * on this network, then the same path as any VoIP call. */
            localcall_target_t t;
            char ip[16];
            esp_err_t r = localcall_get(a->arg, &t) ? localcall_resolve(a->arg, ip, sizeof(ip)) : ESP_ERR_NOT_FOUND;
            if (r == ESP_OK) r = voip_dial_target(line, ip, t.port, t.user);
            if (r == ESP_OK) {
                strncpy(s_line[line].last_number, t.user, sizeof(s_line[line].last_number) - 1);
                voip_progress_start(line);
                s_line[line].state = TEL_RINGBACK;
                s_line[line].peer = PEER_VOIP;
                activity_log("Line %d: calling %s (%s:%u), local call target", line + 1, t.name[0] ? t.name : t.user, ip,
                             (unsigned)t.port);
            } else {
                ESP_LOGW(TAG, "line %d: local call target %d -> %s (reorder)", line, a->arg, esp_err_to_name(r));
                activity_log(r == ESP_ERR_NOT_FOUND ? "Line %d: can't find that local call target on the network"
                             : !homecall_number(line)[0] ? "Line %d: give this line a board-to-board number first"
                             : "Line %d: can't call that target right now", line + 1);
                play_persistent(line, TONE_REORDER, TEL_REORDER);
            }
            break;
        }

        case ACT_BT_DIAL: {
            /* Only reachable on the Bluetooth line with the module enabled
             * (process_digit() gates dialplan_set_bt_dialout()). The call's
             * own audio -- network ringback, then the far end -- comes back
             * over SCO, so the line goes straight to passthrough instead of
             * playing a local ringback that would fight the BM64's output. */
            strncpy(s_line[line].last_number, a->number, sizeof(s_line[line].last_number) - 1);
            esp_err_t r = bt_companion_get_status().bt_connected
                              ? bt_companion_make_call(a->number) : ESP_ERR_INVALID_STATE;
            if (r == ESP_OK) {
                activity_log("Line %d: dialing %s via Bluetooth", line + 1, a->number);
                enter_bt_passthrough(line);
            } else {
                ESP_LOGW(TAG, "line %d: Bluetooth dial %s -> %s (reorder)",
                         line, a->number, esp_err_to_name(r));
                activity_log("Line %d: can't dial %s -- no phone connected over Bluetooth",
                             line + 1, a->number);
                play_persistent(line, TONE_REORDER, TEL_REORDER);
            }
            break;
        }

        case ACT_CALLBACK:
            cbk_schedule(line, "", 2, 4);
            activity_log("Line %d: ring back: hang up and the phone rings", line + 1);
            play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
            break;

        case ACT_WIFI_SETUP: {
            /* Restarting cuts every line: not while the other one is in use. */
            int other = 1 - line;
            if (other < NLINES_ACTIVE && s_line[other].state != TEL_IDLE) {
                activity_log("Line %d: Wi-Fi setup refused: the other line is in use", line + 1);
                play_persistent(line, TONE_REORDER, TEL_REORDER);
                break;
            }
            s_line[line].wifi_setup = true;
            audio_tx_silence(line);
            if (player_play(line, WIFI_SETUP_CLIP, clip_done_cb, NULL) == ESP_OK) {
                s_line[line].state = TEL_PLAYING;
            } else {
                play_transient(line, TONE_CONFIRM, 1200, TEL_DIALTONE, TEL_DIALTONE);
            }
            break;
        }

        case ACT_WIFI_METER:
            audio_tx_silence(line);
            s_line[line].sig_meter = true;
            s_line[line].sig_next_us = esp_timer_get_time() + 500000;   /* a moment of quiet first */
            s_line[line].sig_end_us = esp_timer_get_time() + SIG_METER_MAX_US;
            s_line[line].state = TEL_PLAYING;
            activity_log("Line %d: Wi-Fi signal meter (%d dBm)", line + 1, wifi_rssi());
            break;

        case ACT_CLOCK: {
            audio_tx_silence(line);
            esp_err_t err = timeclock_start(line, a->arg ? CLK_STYLE_PHONE : CLK_STYLE_WWV);
            if (err == ESP_OK) {
                s_line[line].clk = true;
                s_line[line].clk_end_us = esp_timer_get_time() + CLOCK_MAX_US;
                s_line[line].state = TEL_PLAYING;
                activity_log("Line %d: speaking clock (%s)", line + 1, a->arg ? "telephone style" : "WWV style");
            } else {
                ESP_LOGW(TAG, "line %d: speaking clock: %s (the board's clock isn't set yet?)", line, esp_err_to_name(err));
                play_persistent(line, TONE_REORDER, TEL_REORDER);
            }
            break;
        }

        case ACT_PHRASE: {
            char clip[STORAGE_MAX_NAME];
            if (phrases_next(a->arg, clip, sizeof(clip)) && play_clip_any_ext(line, clip) == ESP_OK) {
                s_line[line].state = TEL_PLAYING;
                activity_log("Line %d: phrase list %d: %s", line + 1, a->arg + 1, clip);
            } else {
                activity_log("Line %d: phrase list %d has no phrases with audio yet", line + 1, a->arg + 1);
                play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
            }
            break;
        }

        case ACT_HUNT: {
            hunt_play_t hp;
            hunt_dialed(a->arg, &hp);
            char wclip[STORAGE_MAX_NAME];
            if (hp.too_early) {   /* clues in order, not reached yet: the "try again" message or a wrong number */
                if (hunt_wrong_clip(wclip, sizeof(wclip)) && play_clip_any_ext(line, wclip) == ESP_OK)
                    s_line[line].state = TEL_PLAYING;
                else
                    start_wrong_number(line);
                break;
            }
            hunt_start(line, &hp);
            break;
        }

        case ACT_WRONG_NUMBER: {
            ESP_LOGI(TAG, "line %d: wrong number '%s'", line, s_line[line].coll.buf);
            activity_log("Line %d: wrong number '%s'", line + 1, s_line[line].coll.buf);
            char wclip[STORAGE_MAX_NAME];
            if (hunt_wrong_clip(wclip, sizeof(wclip)) && play_clip_any_ext(line, wclip) == ESP_OK) {
                s_line[line].state = TEL_PLAYING;   /* the scavenger hunt's "try again" */
                break;
            }
            start_wrong_number(line);
            break;
        }
    }
    dialplan_collector_reset(&s_line[line].coll);
    s_line[line].dialing = false;
}

/* ---- SIP pass-through (voip.h's voip_pt_get()) ----
 *
 * A pass-through line hands the dial plan to the SIP server: lifting the
 * handset calls the server's dial-tone extension (Asterisk's DISA), and every
 * digit after that goes there as an RFC 4733 event. The board's own codes are
 * reached only through the line's local codes prefix (pt_escape.h). If the
 * server can't give dial tone the line falls back to local dialing, unless
 * fallback is off. */

static void process_digit(int line, char ch);

static bool pt_line_on(int line)
{
    /* Payphone mode gates dial tone on coins, which a server can't see. The
     * web UI refuses the combination; this covers a payphone turned on later. */
    return voip_pt_get(line).mode == VOIP_DIAL_DISA && voip_is_enabled() && !payphone_on_line(line);
}

/* Server-numbers mode: the same exclusions as DISA. */
static bool sip_line_on(int line)
{
    return voip_pt_get(line).mode == VOIP_DIAL_SERVER && voip_is_enabled() && !payphone_on_line(line);
}

/* Reorder after the server call ended: the off-hook alert follows after its
 * usual dwell, as it does from dial tone. */
static void pt_play_reorder(int line)
{
    play_persistent(line, TONE_REORDER, TEL_REORDER);
    board_offhook_alert_t roh = board_offhook_alert_get();
    s_line[line].offhook_alert_at_us =
        roh.enabled ? esp_timer_get_time() + (int64_t)roh.seconds * 1000000 : 0;
    s_line[line].pt_reorder = true;
}

/* An outbound VoIP call was placed: quiet until the far end rings or sends
 * its own audio, as on the phone network. */
#define VOIP_RINGBACK_FALLBACK_US (4 * 1000000LL)
static void voip_progress_start(int line)
{
    audio_tx_silence(line);
    s_line[line].voip_rang = false;
    s_line[line].voip_early = false;
    s_line[line].voip_ringback_at_us = esp_timer_get_time() + VOIP_RINGBACK_FALLBACK_US;
}

/* An outbound VoIP call that was never answered: busy for a busy or
 * declined number -- by its SIP code, or by its Q.850 cause (17 user busy,
 * 21 call rejected) whatever code carried it, since Asterisk sends a
 * decline as 403 -- reorder for the rest (no such number, not allowed,
 * unavailable, congestion, no response). */
static void voip_call_failed(int line)
{
    int r = voip_last_result(line);
    int cause = voip_last_cause(line);
    bool busy = r == 486 || r == 600 || r == 603 || cause == 17 || cause == 21;
    char rb[40];
    activity_log("Line %d: call didn't go through (%s)", line + 1, pt_result_text(r, rb, sizeof(rb)));
    s_line[line].peer = PEER_NONE;
    if (busy) play_persistent(line, TONE_BUSY, TEL_BUSY);
    else pt_play_reorder(line);
}

static const char *pt_result_text(int result, char *buf, size_t len)
{
    if (result == VOIP_RESULT_TIMEOUT) return "no answer from the server in time";
    if (result == VOIP_RESULT_NO_MEDIA) return "answered, but the audio couldn't start";
    if (result > 0) { snprintf(buf, len, "the server answered SIP %d", result); return buf; }
    return "the call ended before it was answered";
}

/* The server can't give dial tone: local dial tone and the digits dialed so
 * far into the local dial plan (fallback on), or reorder. */
static void pt_fail(int line, const char *why)
{
    line_t *L = &s_line[line];
    char replay[PT_BUF_MAX + PT_ESCAPE_MAX + 1];
    snprintf(replay, sizeof(replay), "%s%s", L->pt_buf, pt_escape_held(&L->pt_esc));
    bool fb = voip_pt_fallback();
    snprintf(L->pt_status, sizeof(L->pt_status), "%s%s", why, fb ? " (used local dialing)" : "");
    ESP_LOGW(TAG, "line %d: no server dial tone: %s -- %s", line, why, fb ? "local dial tone" : "reorder");
    activity_log("Line %d: no server dial tone (%s)%s", line + 1, why, fb ? ", using this phone's dial tone" : "");
    L->pt_call = false;
    L->peer = PEER_NONE;
    L->pt_n = 0;
    L->pt_buf[0] = '\0';
    if (!fb) {
        pt_play_reorder(line);
        return;
    }
    enter_dialtone(line);
    for (const char *p = replay; *p; p++) process_digit(line, *p);
}

static void pt_start(int line)
{
    line_t *L = &s_line[line];
    voip_pt_cfg_t c = voip_pt_get(line);
    L->pt_n = 0;
    L->pt_buf[0] = '\0';
    L->pt_reorder = false;
    L->last_number[0] = '\0';
    pt_escape_init(&L->pt_esc, c.escape);
    dialplan_collector_reset(&L->coll);
    L->dialing = false;
    L->tone_return_us = 0;
    if (!voip_is_registered(line)) {
        pt_fail(line, "the line isn't registered");
        return;
    }
    esp_err_t r = voip_dial_exten(line, c.hotline);
    if (r != ESP_OK) {
        pt_fail(line, r == ESP_ERR_INVALID_STATE ? "the server isn't reachable" : "the call couldn't be placed");
        return;
    }
    /* Local dial tone covers the INVITE and auth round trips: no dead air. */
    audio_tx_tone(line, TONE_DIAL);
    L->state = TEL_PT_CONNECTING;
    L->peer = PEER_VOIP;
    L->pt_call = true;
    ESP_LOGI(TAG, "line %d: calling the server's dial tone '%s'", line, c.hotline);
}

/* One digit that goes to the server: sent now if the call is up, else held. */
static void pt_forward(int line, char ch)
{
    line_t *L = &s_line[line];
    size_t ln = strlen(L->last_number);
    if (ln < sizeof(L->last_number) - 1) { L->last_number[ln] = ch; L->last_number[ln + 1] = '\0'; }
    if (L->state == TEL_INCALL) {
        esp_err_t r = voip_send_dtmf(line, ch);
        if (r == ESP_OK) ESP_LOGI(TAG, "line %d: digit '%c' sent to the server", line, ch);
        else ESP_LOGW(TAG, "line %d: digit '%c' not sent: %s", line, ch, esp_err_to_name(r));
    } else if (L->pt_n < PT_BUF_MAX) {
        L->pt_buf[L->pt_n++] = ch;
        L->pt_buf[L->pt_n] = '\0';
    } else {
        ESP_LOGW(TAG, "line %d: digit '%c' dropped: %d already wait for the server", line, ch, PT_BUF_MAX);
    }
}

/* The local codes prefix was dialed: end the server call, board dial tone. */
static void pt_to_local(int line)
{
    ESP_LOGI(TAG, "line %d: local codes prefix -- this phone's dial codes", line);
    activity_log("Line %d: local codes prefix dialed", line + 1);
    voip_hangup(line);   /* BYE, or CANCEL if the server hasn't answered yet */
    s_line[line].pt_call = false;
    s_line[line].peer = PEER_NONE;
    s_line[line].last_number[0] = '\0';
    enter_dialtone(line);
}

static void pt_digit(int line, char ch)
{
    line_t *L = &s_line[line];
    if (L->state == TEL_PT_CONNECTING) audio_tx_silence(line);   /* dial tone stops on the first digit */
    char out[PT_ESCAPE_MAX + 2];
    size_t n = 0;
    switch (pt_escape_feed(&L->pt_esc, ch, out, &n)) {
    case PT_ESC_LOCAL:
        pt_to_local(line);
        break;
    case PT_ESC_HOLD:
        break;
    case PT_ESC_FORWARD:
        for (size_t i = 0; i < n; i++) pt_forward(line, out[i]);
        break;
    }
}

/* The server answered the dial-tone call: its audio, then the waiting digits. */
static void pt_answered(int line)
{
    line_t *L = &s_line[line];
    audio_tx_external(line, true);
    L->state = TEL_INCALL;
    strlcpy(L->pt_status, "Server dial tone OK", sizeof(L->pt_status));
    activity_log("Line %d: server dial tone", line + 1);
    for (uint8_t i = 0; i < L->pt_n; i++) {
        esp_err_t r = voip_send_dtmf(line, L->pt_buf[i]);
        if (r != ESP_OK) ESP_LOGW(TAG, "line %d: held digit '%c' not sent: %s", line, L->pt_buf[i], esp_err_to_name(r));
    }
    L->pt_n = 0;
    L->pt_buf[0] = '\0';
}

/* ---- Server-numbers mode (VOIP_DIAL_SERVER) ----
 * This phone's dial tone; the number is collected here and sent to the
 * server when the pause (dialplan_interdigit_ms()) or # ends it. A call that
 * starts with the local codes prefix gets fresh dial tone and the board's own
 * codes instead. Only the start of a call is checked for the prefix, as in
 * DISA mode. */
static void sip_send(int line)
{
    line_t *L = &s_line[line];
    /* Prefix digits still held (the pause came mid-prefix) are the number's. */
    char num[sizeof(L->sip_num)];
    snprintf(num, sizeof(num), "%s%s", L->sip_num, pt_escape_held(&L->pt_esc));
    L->sip_collect = false;
    L->dialing = false;
    L->sip_n = 0;
    L->sip_num[0] = '\0';
    if (!num[0]) {   /* only a # that ended nothing: start over */
        enter_dialtone(line);
        return;
    }
    dialplan_action_t a = { .kind = ACT_VOIP_DIAL };
    strlcpy(a.number, num, sizeof(a.number));
    ESP_LOGI(TAG, "line %d: number %s goes to the server", line, num);
    handle_action(line, &a);
}

/* One digit on a server-numbers line. False: not ours, so the dial plan
 * takes it (the prefix was dialed, or the line fell back to local dialing). */
static bool sip_digit(int line, char ch)
{
    line_t *L = &s_line[line];
    if (L->sip_local || !sip_line_on(line)) return false;
    if (L->state != TEL_DIALTONE && L->state != TEL_DIALING) return false;
    if (!L->sip_collect) {
        if (ch == '#') return true;   /* nothing dialed yet: # means nothing */
        if (!voip_is_registered(line) && voip_pt_fallback()) {
            /* Nowhere to send a number: this phone's codes, no prefix needed. */
            L->sip_local = true;
            snprintf(L->pt_status, sizeof(L->pt_status), "the line isn't registered (used local dialing)");
            activity_log("Line %d: not registered, using this phone's dial codes", line + 1);
            return false;
        }
        pt_escape_init(&L->pt_esc, voip_pt_get(line).escape);
        L->sip_collect = true;
        L->sip_n = 0;
        L->sip_num[0] = '\0';
        L->last_number[0] = '\0';
    }
    if (L->state == TEL_DIALTONE) audio_tx_silence(line);   /* dial tone stops on the first digit */
    L->state = TEL_DIALING;
    L->dialing = true;
    L->last_digit_us = esp_timer_get_time();
    if (dialplan_modes()->readback_digits) readback_digit(line, ch);

    char out[PT_ESCAPE_MAX + 2];
    size_t n = 0;
    switch (pt_escape_feed(&L->pt_esc, ch, out, &n)) {
    case PT_ESC_LOCAL:
        ESP_LOGI(TAG, "line %d: local codes prefix -- this phone's dial codes", line);
        activity_log("Line %d: local codes prefix dialed", line + 1);
        enter_dialtone(line);       /* resets sip_local: set it after */
        L->sip_local = true;
        break;
    case PT_ESC_HOLD:
        break;
    case PT_ESC_FORWARD:
        for (size_t i = 0; i < n; i++) {
            if (out[i] == '#') {
                if (L->sip_n) sip_send(line);
                return true;
            }
            if (L->sip_n < sizeof(L->sip_num) - 1) {
                L->sip_num[L->sip_n++] = out[i];
                L->sip_num[L->sip_n] = '\0';
            }
        }
        break;
    }
    return true;
}

static void process_digit(int line, char ch)
{
    if (s_line[line].kc_keys < UINT8_MAX) s_line[line].kc_keys++;
    if (s_monitor_suppress) return; /* pulsemon/tonemon active: don't feed the dial plan */

    /* Pass-through: digits go to the server, not the dial plan or the in-call
     * voice-effect keys (an IVR needs every key). */
    if (s_line[line].pt_call &&
        (s_line[line].state == TEL_PT_CONNECTING || s_line[line].state == TEL_INCALL)) {
        pt_digit(line, ch);
        return;
    }

    tel_state_t st = s_line[line].state;
    /* Any other SIP call (an answered one, a number sent in the INVITE, or a
     * board-to-board call): the far end may be an IVR or voicemail menu, so
     * every digit goes there. With voice effects on, an effect key also
     * switches the effect (in_call_key() does nothing with them off). */
    if (st == TEL_INCALL && s_line[line].peer == PEER_VOIP) {
        esp_err_t r = voip_send_dtmf(line, ch);
        if (r == ESP_OK) ESP_LOGI(TAG, "line %d: in-call digit '%c' sent to the far end", line, ch);
        else ESP_LOGW(TAG, "line %d: in-call digit '%c' not sent: %s", line, ch, esp_err_to_name(r));
        in_call_key(line, ch);
        return;
    }
    if (st == TEL_INCALL) {
        in_call_key(line, ch);
        return;
    }
    if (st == TEL_TIMER_ENTRY) {
        timer_digit(line, ch);
        return;
    }
    if (st == TEL_PLAYING && s_line[line].msg_active) {
        msg_key(line, ch);
        return;
    }
    if (st == TEL_PLAYING && s_line[line].hq_stage && s_line[line].hq_stage != 4) {
        hq_digit(line, ch);   /* the answer to a hunt question */
        return;
    }
    if (st == TEL_PLAYING && (s_line[line].hq_next || s_line[line].hq_stage == 4)) return;   /* the hunt goes on in this call */
    if (st == TEL_PLAYING && s_line[line].sig_meter) {
        /* Any key stops the signal meter and is dialled as usual. */
        s_line[line].sig_meter = false;
        audio_tx_silence(line);
        s_line[line].state = TEL_DIALTONE;
        dialplan_collector_reset(&s_line[line].coll);
        st = TEL_DIALTONE;
    }
    if (st == TEL_PLAYING && s_line[line].clk) {
        /* Any key stops the speaking clock and is dialled as usual. */
        s_line[line].clk = false;
        timeclock_stop(line);
        audio_tx_silence(line);
        s_line[line].state = TEL_DIALTONE;
        dialplan_collector_reset(&s_line[line].coll);
        st = TEL_DIALTONE;
    }
    if (st == TEL_PLAYING && s_line[line].rep_stage) {
        /* A hunt clue is playing or just ended: 2 plays it again; anything
         * else stops it and is dialled as usual. */
        player_stop_and_wait(line, 150);
        if (ch == HUNT_REPEAT_KEY) {
            audio_tx_silence(line);
            if (play_clip_any_ext(line, s_line[line].rep_clip) == ESP_OK) {
                s_line[line].rep_stage = 1;
                activity_log("Line %d: hunt clue again", line + 1);
                return;
            }
        }
        s_line[line].rep_stage = 0;
        audio_tx_silence(line);
        s_line[line].state = TEL_DIALTONE;
        dialplan_collector_reset(&s_line[line].coll);
        st = TEL_DIALTONE;
    }
    if (st == TEL_PLAYING && (s_line[line].coin_playing ||
                              esp_timer_get_time() < s_line[line].coin_tail_until_us)) {
        /* A coin's message, or the quiet after it before dial tone, is playing: a
         * key stops it and is dialled. Someone who starts dialling as soon as the
         * coin drops lost the first digit here (6587 went out as 587). Coins still
         * waiting to be announced, and a number held for the coins, give way to it. */
        player_stop_and_wait(line, 150);
        s_line[line].coin_playing = false;
        s_line[line].coin_q_n = 0;
        s_line[line].coin_tail_until_us = 0;
        s_line[line].coin_held = false;
        s_line[line].tone_return_us = 0;
        audio_tx_silence(line);
        s_line[line].state = TEL_DIALTONE;
        dialplan_collector_reset(&s_line[line].coll);
        st = TEL_DIALTONE;
    }
    if (st != TEL_DIALTONE && st != TEL_DIALING && st != TEL_COIN_WAIT) {
        return; /* ignore digits unless we're expecting them */
    }
    if (sip_digit(line, ch)) return;
    if (!dialplan_key_usable(&s_line[line].coll, ch)) return;
    if (st == TEL_COIN_WAIT) {
        coin_wait_end(line);   /* dialing anyway: stop asking */
        s_line[line].coin_held = false;   /* a new number replaces the held one */
    }
    if (st == TEL_DIALTONE || s_line[line].dialout_tone) {
        audio_tx_silence(line); /* stop dial tone on first digit (or the dial-out tone on the next) */
        s_line[line].dialout_tone = false;
    }
    s_line[line].kc_dialed = true;
    s_line[line].state = TEL_DIALING;
    s_line[line].dialing = true;
    s_line[line].last_digit_us = esp_timer_get_time();

    /* optional digit readback: the digit spoken (0.wav..9.wav), or a short
     * touch-tone burst without them; collection is unaffected */
    if (dialplan_modes()->readback_digits) {
        readback_digit(line, ch);
    }

    bool bt_out = line == bt_companion_line() && bt_companion_active() && bt_companion_can_dial();
    dialplan_set_bt_dialout(bt_out);
    dialplan_action_t a = dialplan_feed(&s_line[line].coll, line, ch);
    if (bt_out && a.kind == ACT_NONE && s_line[line].coll.len == 1 &&
        s_line[line].coll.buf[0] == DIALPLAN_BT_PREFIX) {
        /* Dialed 9 for an outside line: dial tone pulses, then steady again. */
        audio_tx_tone(line, TONE_DIAL_OUT);
        s_line[line].dialout_tone = true;
    }
    ESP_LOGD(TAG, "line %d: digit '%c' -> collected '%s', action kind=%d", line,
             ch, s_line[line].coll.buf, a.kind);
    if (a.kind != ACT_NONE) {
        handle_action(line, &a);
    }
}

/* The coins now cover the number dialed before them: dial it, as if it had just been dialed. */
static void coin_redial(int line)
{
    line_t *L = &s_line[line];
    L->coin_held = false;
    dialplan_action_t a = L->coin_act;
    audio_tx_silence(line);
    L->seq = NULL;
    L->coll = L->coin_coll;
    L->dialing = false;
    L->state = TEL_DIALING;
    payphone_logf(line, "paid: dialing %s", L->coll.buf[0] ? L->coll.buf : a.number);
    handle_action(line, &a);
}

/* True while `line` is mid-answering-machine-activity (playing its
 * greeting, mid-beep, or actually recording) -- shared by both barge-in
 * branches in on_offhook() below. */
static bool am_active(int line)
{
    return s_line[line].rec_purpose == REC_VOICEMAIL &&
        (s_line[line].state == TEL_PLAYING_RECORD_PROMPT ||
         s_line[line].state == TEL_RECORD_BEEP ||
         s_line[line].state == TEL_RECORDING);
}

/* ---- main event handlers ---- */
static void on_offhook(int line)
{
    key_check_reset(line);
    s_line[line].ring_pickup = false;
    if (s_line[line].timer_end_us && esp_timer_get_time() >= s_line[line].timer_end_us) {
        /* Picked up the ringing timer: say so once the line is on dial tone. */
        s_line[line].timer_end_us = 0;
        s_line[line].timer_rounds = 0;
        s_line[line].timer_ringing = false;
        s_line[line].timer_announce = true;
        s_line[line].ring_pickup = true;
    }
    if (s_line[line].cbk_ringing) {
        /* Picked up the ring-back: its clip (if any) once on dial tone. */
        s_line[line].cbk_ringing = false;
        s_line[line].cbk_due_us = 0;
        s_line[line].cbk_announce = s_line[line].cbk_clip[0] != '\0';
        s_line[line].ring_pickup = true;
    }
    if (s_line[line].alarm_at && clock_is_set() && time(NULL) >= s_line[line].alarm_at) {
        /* Picked up the ringing alarm. */
        s_line[line].alarm_at = 0;
        s_line[line].alarm_rounds = 0;
        s_line[line].alarm_ringing = false;
        s_line[line].alarm_announce = true;
        s_line[line].ring_pickup = true;
        alarm_save(line);
    }
    if (bt_companion_should_intercept(line)) {
        bool music_only = !bt_companion_call_live();
        activity_log(music_only ? "Line %d: picked up while the paired phone plays audio"
                                : "Line %d: picked up the paired phone's call", line + 1);
        enter_bt_passthrough(line);
        s_line[line].bt_music_pass = music_only;
        s_line[line].bt_music_seen_us = esp_timer_get_time();
        return;
    }
    tel_state_t st = s_line[line].state;
    if (st == TEL_RINGING && s_line[line].peer == PEER_BT) {
        /* Lifting the handset answers the paired phone's call, just as a
         * Bluetooth headset would. ag1170 has already silenced the bell (its
         * ring-trip path stops ringing on off-hook). */
        bt_companion_accept_call();
        activity_log("Line %d: answered Bluetooth call%s%s", line + 1,
                     s_line[line].caller_number[0] ? " from " : "", s_line[line].caller_number);
        enter_bt_passthrough(line);
        return;
    }
    if (st == TEL_RINGING) {
        /* answering an incoming call */
        int peer = s_line[line].peer;
        if (peer == PEER_VOIP) {
            if (voip_answer(line) == ESP_OK) {
                audio_tx_external(line, true);
                s_line[line].state = TEL_INCALL;
            } else {
                play_persistent(line, TONE_REORDER, TEL_REORDER);
            }
        } else if (peer >= 0 && peer < NLINES) {
            /* Barge-in: peer might be running the answering machine on OUR
             * behalf right now (an unanswered call to us that timed out and
             * got auto-answered -- see auto_answer(), which deliberately
             * leaves `line` sitting in TEL_RINGING with peer still set so a
             * real pickup lands exactly here instead of nowhere). */
            if (am_active(peer) && s_line[peer].state == TEL_RECORDING) {
                /* Mid-recording: recorder's done callback reliably fires
                 * even on an explicit stop (unlike player's, below), so
                 * defer the bridge to IN_REC_DONE instead of racing
                 * recorder.c's teardown. */
                s_line[peer].am_bargein = true;
                recorder_stop(peer);
            } else if (am_active(peer)) {
                /* Still playing the greeting, or mid-beep -- player_stop()
                 * does NOT reliably fire IN_CLIP_DONE on an explicit stop
                 * (finish()'s call_cb is tied to whether playback actually
                 * ran to completion), so there's nothing to defer to;
                 * bridge immediately instead of waiting for an event that
                 * might never come. */
                player_stop(peer);
                s_line[peer].tone_return_us = 0; /* in case the beep's own timer is what's running */
                s_line[peer].rec_purpose = REC_NONE;
                connect_bridge(line, peer);
            } else {
                connect_bridge(line, peer);
            }
        } else {
            enter_dialtone(line);
        }
        return;
    }
    /* Barge-in: this line itself was auto-answered as the machine for an
     * incoming VoIP call (state already moved off RINGING) -- a real pickup
     * now means take the call live instead. voip_answer() already ran
     * during auto-answer, so the SIP side stays as-is -- just switch what's
     * happening locally from machine to live audio. */
    if (am_active(line) && s_line[line].peer == PEER_VOIP) {
        if (st == TEL_RECORDING) recorder_stop(line); else player_stop(line);
        s_line[line].rec_purpose = REC_NONE;
        audio_set_uplink_inject(line, false); /* real mic reaches the far end again, not this line's own TX */
        s_line[line].state = TEL_INCALL;
        activity_log("Line %d: picked up during answering machine -- live", line + 1);
        return;
    }
    /* normal pickup -- after an unacknowledged brownout restart, the first
     * pickup hears the "battery running flat" tone, then dial tone. */
    if (board_power_warning_announce()) {
        play_transient(line, TONE_LOW_POWER, TONE_LOW_POWER_MS, TEL_REORDER, TEL_DIALTONE);
        return;
    }
    /* SIP pass-through: the server plays dial tone and takes the digits. Not
     * when the pickup answers the timer or alarm bell, whose message plays on
     * the board's own dial tone. */
    if (pt_line_on(line) && !s_line[line].ring_pickup) {
        pt_start(line);
        return;
    }
    /* payphone: a coin first, except when the phone rang for a timer/alarm */
    if (coin_needed(line) && !s_line[line].ring_pickup) enter_coin_wait(line);
    else {
        enter_dialtone(line);
        /* Optional: busy tone instead of dial tone while off Wi-Fi (dialling still works). */
        if (!s_line[line].ring_pickup && board_nowifi_tone_get() && !wifi_is_connected())
            audio_tx_tone(line, TONE_BUSY);
    }
}

static void on_onhook(int line)
{
    /* Hanging up ends a recording: stop it and let IN_REC_DONE finalize
     * (archive keeps what was captured; a callback is abandoned since the
     * caller is gone). Don't enter_idle here -- the done handler does. */
    if (s_line[line].state == TEL_RECORDING) {
        recorder_stop(line);
        return;
    }
    /* Hanging up right after the minutes counts as "done": a single digit
     * would otherwise wait out its 3 seconds and be lost. */
    if (s_line[line].state == TEL_TIMER_ENTRY) timer_hung_up(line);
    s_line[line].rep_stage = 0;
    if (s_line[line].hq_stage && s_line[line].hq_stage != 4) {
        /* Hung up before answering: the step stays open (it rings again if it came as a call). */
        int step = (int)s_line[line].hq_step - 1;
        s_line[line].hq_stage = 0;
        hunt_question_abandoned(step);
    } else if (s_line[line].hq_next) {
        hunt_question_abandoned(s_line[line].hq_next - 1);   /* hung up before the next step began */
    }
    s_line[line].hq_stage = 0;
    s_line[line].hq_next = 0;
    /* Hung up during 888's message: it was dialled, so go ahead. */
    if (s_line[line].wifi_setup) { player_stop(line); wifi_setup_go(line); }
    /* A ring-back asked for while the handset was up starts counting now. */
    if (s_line[line].cbk_wait_onhook) {
        s_line[line].cbk_wait_onhook = false;
        int64_t d = s_line[line].cbk_delay_us < 2000000 ? 2000000 : s_line[line].cbk_delay_us;
        s_line[line].cbk_due_us = esp_timer_get_time() + d;
    }
    end_call(line);
}

static void on_voip_incoming(int line)
{
    if (s_line[line].state != TEL_IDLE) {
        voip_busy(line);
        return;
    }
    /* Snapshot caller ID now: voip clears it when the call ends, but the
     * web UI wants to still show who last called after that. */
    strlcpy(s_line[line].caller_name, voip_peer_name(line), sizeof(s_line[line].caller_name));
    strlcpy(s_line[line].caller_number, voip_peer_number(line), sizeof(s_line[line].caller_number));
    ESP_LOGI(TAG, "line %d: ringing -- caller %s <%s>", line,
             s_line[line].caller_name[0] ? s_line[line].caller_name : "(no name)",
             s_line[line].caller_number);
    activity_log("Line %d: ringing -- caller %s <%s>", line + 1,
                  s_line[line].caller_name[0] ? s_line[line].caller_name : "(no name)",
                  s_line[line].caller_number);
    webhook_eventf("ring", line, "%s <%s>", s_line[line].caller_name, s_line[line].caller_number);
    s_line[line].state = TEL_RINGING;
    s_line[line].peer = PEER_VOIP;
    start_ring(line, false);
}

/* The paired phone's call state changed (or a caller ID arrived for a call
 * already ringing). Only line 0 carries Bluetooth audio, see
 * bt_companion_line(). */
static void on_bt_call(int line, bt_call_state_t cs)
{
    const char *cid = bt_companion_get_status().caller_id;
    tel_state_t st = s_line[line].state;
    bool ringing_for_bt = (st == TEL_RINGING && s_line[line].peer == PEER_BT);

    if (cs == BT_CALL_INCOMING) {
        if (ringing_for_bt) {
            /* Already ringing -- a caller ID that arrived after the ring. */
            if (cid[0]) strlcpy(s_line[line].caller_number, cid, sizeof(s_line[line].caller_number));
            return;
        }
        if (st != TEL_IDLE || line_offhook(line)) {
            /* Line busy, or the handset is already up (e.g. mid-call with the
             * other connected device, or listening to music) -- an off-hook
             * phone can't be rung. The ringing device rings on its own. */
            ESP_LOGI(TAG, "line %d: Bluetooth call incoming but line busy (%s) -- not ringing",
                     line, telephony_state_name(st));
            return;
        }
        s_line[line].caller_name[0] = '\0';
        strlcpy(s_line[line].caller_number, cid, sizeof(s_line[line].caller_number));
        ESP_LOGI(TAG, "line %d: ringing -- Bluetooth call%s%s", line, cid[0] ? " from " : "", cid);
        activity_log("Line %d: ringing -- Bluetooth call%s%s", line + 1, cid[0] ? " from " : "", cid);
        webhook_eventf("ring", line, "Bluetooth %s", cid);
        s_line[line].state = TEL_RINGING;
        s_line[line].peer = PEER_BT;
        start_ring(line, false);
        return;
    }

    /* No longer ringing anywhere. The merged state (see bt_companion.h) could
     * have moved to anything -- answered on the phone, declined, caller gave
     * up, or another connected device's call now being the one reported --
     * and in every case the bell must stop. */
    if (ringing_for_bt) {
        ag1170_ring_stop(line);
        if (cs == BT_CALL_ACTIVE || cs == BT_CALL_ACTIVE_WAITING || cs == BT_CALL_ACTIVE_HOLD) {
            /* Answered on the phone itself. The call stays there; lifting the
             * handset afterwards still picks it up, since a live connection
             * routes pickup into passthrough. */
            activity_log("Line %d: Bluetooth call answered on the phone", line + 1);
        } else {
            activity_log("Line %d: missed Bluetooth call%s%s", line + 1,
                         s_line[line].caller_number[0] ? " from " : "", s_line[line].caller_number);
        }
        enter_idle(line);
        return;
    }
    if (cs == BT_CALL_IDLE && st == TEL_BT_PASSTHROUGH) {
        /* Far end hung up, the dial-out failed, or the call was moved back
         * to the phone. Like the phone network: reorder until hang-up. SCO
         * is down by now, so the codec has the Vin node to itself again. */
        activity_log("Line %d: Bluetooth call ended", line + 1);
        play_persistent(line, TONE_REORDER, TEL_REORDER);
        return;
    }
    if (bt_companion_call_live() && (st == TEL_DIALTONE || st == TEL_DIALING)) {
        /* A call started from the phone itself while this handset was up
         * (dialing on the phone with the audio routed here). */
        activity_log("Line %d: picked up the paired phone's call", line + 1);
        enter_bt_passthrough(line);
    }
}

static volatile uint32_t s_heartbeat;
uint32_t telephony_heartbeat(void) { return s_heartbeat; }

static void pt_tick(void);
static void fsm_task(void *arg)
{
    const TickType_t tick = pdMS_TO_TICKS(10);
    while (1) {
        in_evt_t e;
        s_heartbeat++;
        if (s_pt_cap) pt_tick();
        while (xQueueReceive(s_q, &e, 0) == pdTRUE) {
            /* Drop events for a line with no hardware (phantom line on a
             * board configured for fewer lines than the array width). */
            if (e.line < 0 || e.line >= NLINES_ACTIVE) continue;
            switch (e.type) {
                case IN_OFFHOOK:        bt_companion_wake();   /* Bluetooth asleep: lifting a handset wakes it */
                                        webhook_event("offhook", e.line, NULL);
                                        callcap_hook(e.line, true);   /* before the dial tone starts */
                                        on_offhook(e.line); break;
                case IN_ONHOOK:         webhook_event("onhook", e.line, NULL);
                                        callcap_hook(e.line, false);
                                        on_onhook(e.line);  break;
                case IN_DIGIT:
                    if (e.kind && s_line[e.line].state == TEL_INCALL) {
                        ESP_LOGI(TAG, "line %d: in-call key '%c' ignored: louder in the earpiece "
                                 "(%u) than the mic (%u), so the far end's tone",
                                 e.line, e.digit, s_line[e.line].ear_hold, s_line[e.line].mic_hold);
                        break;
                    }
                    process_digit(e.line, e.digit);
                    break;
                case IN_VOIP_INCOMING:  bt_companion_wake();
                                        on_voip_incoming(e.line); break;
                case IN_BT_CALL:        on_bt_call(e.line, (bt_call_state_t)e.digit); break;
                case IN_COIN:           on_coin(e.line, (signed char)e.digit, (payphone_src_t)e.kind); break;
                case IN_VOIP_RINGING:
                    if (s_line[e.line].state == TEL_RINGBACK && s_line[e.line].peer == PEER_VOIP &&
                        !s_line[e.line].pt_call && !s_line[e.line].voip_early && !s_line[e.line].voip_rang) {
                        s_line[e.line].voip_rang = true;
                        audio_tx_tone(e.line, TONE_RINGBACK);
                    }
                    break;
                case IN_VOIP_EARLY:
                    /* The far end's own ringback, busy tone or announcement. */
                    if (s_line[e.line].state == TEL_RINGBACK && s_line[e.line].peer == PEER_VOIP &&
                        !s_line[e.line].pt_call) {
                        s_line[e.line].voip_early = true;
                        audio_tx_external(e.line, true);
                    }
                    break;
                case IN_VOIP_ANSWERED:
                    if (s_line[e.line].state == TEL_PT_CONNECTING && s_line[e.line].pt_call) {
                        pt_answered(e.line);
                    } else if (s_line[e.line].state == TEL_RINGBACK) {
                        audio_tx_external(e.line, true);
                        s_line[e.line].state = TEL_INCALL;
                    }
                    break;
                case IN_VOIP_CLOSED:
                    /* Far end hung up (or declined/never answered). Give
                     * dial tone if still off-hook, ready to dial again
                     * immediately, rather than a persistent reorder tone
                     * that forces an on-hook/off-hook cycle first -- this
                     * is a private extension line, not a PSTN trunk, so
                     * there's no "your call cannot be completed" signal
                     * worth holding up the line for here. */
                    if (s_line[e.line].pt_call && s_line[e.line].state == TEL_PT_CONNECTING) {
                        /* The dial-tone call failed or timed out. */
                        char rb[40];
                        pt_fail(e.line, pt_result_text(voip_last_result(e.line), rb, sizeof(rb)));
                    } else if (s_line[e.line].pt_call) {
                        /* The server hung up a pass-through call (the far end
                         * hung up, or the number didn't go through). The
                         * server plays busy or congestion first; here, like
                         * the phone network, reorder until hang-up -- not
                         * local dial tone, which would make the line look
                         * like it was still the server's. */
                        s_line[e.line].pt_call = false;
                        s_line[e.line].peer = PEER_NONE;
                        activity_log("Line %d: server call ended", e.line + 1);
                        if (line_offhook(e.line)) pt_play_reorder(e.line);
                        else enter_idle(e.line);
                    } else if (s_line[e.line].peer == PEER_VOIP && s_line[e.line].state == TEL_RINGBACK &&
                               line_offhook(e.line)) {
                        /* Our call never got answered: say why, as the phone
                         * network does, instead of dial tone. */
                        voip_call_failed(e.line);
                    } else if (s_line[e.line].peer == PEER_VOIP && s_line[e.line].state == TEL_INCALL &&
                               sip_line_on(e.line) && line_offhook(e.line) && !am_active(e.line)) {
                        /* The far end hung up a call this server-numbers line
                         * placed or took: reorder until hang-up, as on a DISA
                         * line, rather than this phone's dial tone. */
                        s_line[e.line].peer = PEER_NONE;
                        activity_log("Line %d: VoIP call ended", e.line + 1);
                        pt_play_reorder(e.line);
                    } else if (s_line[e.line].peer == PEER_VOIP) {
                        /* If we were still ringing (incoming call closed --
                         * caller hung up/CANCELed -- before anyone picked
                         * up), the SLIC's bell is only ever silenced by
                         * ag1170_ring_stop() or an actual answer (service_hook()'s
                         * ring-trip path). Neither happens here on its own --
                         * without this, the physical bell keeps ringing
                         * indefinitely even though the FSM below moves on. */
                        if (s_line[e.line].state == TEL_RINGING)
                            ag1170_ring_stop(e.line);
                        if (am_active(e.line)) {
                            /* Caller hung up mid-greeting/beep/recording on
                             * an auto-answered call -- end_call() stops
                             * whatever's in flight (recorder's done callback
                             * still fires after recorder_stop(), but
                             * IN_REC_DONE's own state-changed guard above
                             * makes that a no-op once this has already run). */
                            end_call(e.line);
                        } else if (line_offhook(e.line)) {
                            enter_dialtone(e.line);
                        } else {
                            enter_idle(e.line);
                        }
                    }
                    break;
                case IN_CLIP_DONE:
                    /* A coin's clip ended: the next waiting coin's starts at once; with none waiting,
                     * the quiet before dial tone returns is also a time a new coin is said at once. */
                    if (s_line[e.line].coin_playing) {
                        s_line[e.line].coin_playing = false;
                        if (s_line[e.line].coin_q_n > 0 && line_offhook(e.line)) {
                            coin_q_play_next(e.line);
                            if (s_line[e.line].coin_playing) break;
                        }
                        s_line[e.line].coin_tail_until_us = esp_timer_get_time() + (int64_t)COIN_TAIL_MS * 1000;
                    }
                    if (s_line[e.line].hq_stage == 4) s_line[e.line].hq_stage = 0;   /* "when right" said: dial tone as usual */
                    if (s_line[e.line].state == TEL_PLAYING && s_line[e.line].hq_next && !s_line[e.line].hq_stage &&
                        line_offhook(e.line)) {
                        /* The next step follows in this call. */
                        int next = s_line[e.line].hq_next - 1;
                        s_line[e.line].hq_next = 0;
                        hunt_play_t nx;
                        hunt_follow(next, &nx);
                        audio_tx_silence(e.line);
                        hunt_start(e.line, &nx);
                        break;
                    }
                    /* Ignore if we've already moved on (e.g. hung up mid-clip --
                     * end_call() already handled state via player_stop()). */
                    if (s_line[e.line].state == TEL_COIN_WAIT && !coin_needed(e.line) && line_offhook(e.line)) {
                        /* Paid by a coin whose message waited behind another's: dial tone, or the held number. */
                        s_line[e.line].coin_next_us = 0;
                        s_line[e.line].coin_alert_us = 0;
                        audio_tx_silence(e.line);
                        s_line[e.line].state = TEL_PLAYING;
                        s_line[e.line].tone_return_us = esp_timer_get_time() +
                            (int64_t)(s_line[e.line].coin_held ? COIN_REDIAL_MS : COIN_TAIL_MS) * 1000;
                        s_line[e.line].tone_return_state = TEL_DIALTONE;
                    } else if (s_line[e.line].state == TEL_COIN_WAIT) {
                        /* The "please deposit" message (or a coin's clip) ended: ask again later. */
                        s_line[e.line].coin_next_us = esp_timer_get_time() +
                            (int64_t)payphone_cfg().repeat_s * 1000000;
                    } else if (s_line[e.line].state == TEL_PLAYING && s_line[e.line].msg_active &&
                               s_line[e.line].msg_stage != MSG_STAGE_END) {
                        msg_clip_done(e.line);
                    } else if (s_line[e.line].state == TEL_PLAYING && s_line[e.line].seq &&
                        s_line[e.line].seq_i < strlen(s_line[e.line].seq)) {
                        s_line[e.line].seq_playing = false;
                        s_line[e.line].seq_next_us = esp_timer_get_time() +
                            seq_gap_us(s_line[e.line].seq, s_line[e.line].seq_i);
                    } else if (s_line[e.line].state == TEL_PLAYING && s_line[e.line].hq_stage == 1 &&
                               line_offhook(e.line)) {
                        /* The question has been asked: listen for the answer. */
                        s_line[e.line].hq_stage = 2;
                        s_line[e.line].hq_last_us = esp_timer_get_time();
                        audio_tx_silence(e.line);
                    } else if (s_line[e.line].state == TEL_PLAYING && s_line[e.line].hq_stage == 3 &&
                               line_offhook(e.line)) {
                        hq_ask(e.line);   /* after the wrong-answer message: the question again */
                    } else if (s_line[e.line].state == TEL_PLAYING && s_line[e.line].rep_stage == 1 &&
                               line_offhook(e.line)) {
                        /* A hunt clue ended: a few quiet seconds in which 2 plays it again. */
                        s_line[e.line].rep_stage = 2;
                        s_line[e.line].rep_until_us = esp_timer_get_time() + REPEAT_WAIT_US;
                        audio_tx_silence(e.line);
                    } else if (s_line[e.line].state == TEL_PLAYING) {
                        s_line[e.line].seq = NULL;
                        /* A moment of quiet before dial tone comes back, so the
                         * end of a message isn't cut off by it. */
                        if (line_offhook(e.line)) {
                            audio_tx_silence(e.line);
                            s_line[e.line].tone_return_us = esp_timer_get_time() + (int64_t)CLIP_TAIL_MS * 1000;
                            s_line[e.line].tone_return_state = TEL_DIALTONE;
                        } else {
                            enter_idle(e.line);
                        }
                    } else if (s_line[e.line].state == TEL_REORDER && s_line[e.line].wrong_msg == 2) {
                        /* The wrong-number message is over: fast busy until the handset goes down. */
                        s_line[e.line].wrong_msg = 0;
                        ESP_LOGI(TAG, "line %d: wrong-number message done", e.line);
                        if (line_offhook(e.line)) play_persistent(e.line, TONE_REORDER, TEL_REORDER);
                        else enter_idle(e.line);
                    } else if (s_line[e.line].state == TEL_TIMER_ENTRY) {
                        /* The question has been asked: wait for the minutes. */
                        s_line[e.line].timer_wait_until_us = esp_timer_get_time() + TIMER_FIRST_DIGIT_WAIT_US;
                    } else if (s_line[e.line].state == TEL_PLAYING_RECORD_PROMPT) {
                        /* The "leave a message after the beep"-style clip
                         * (211's record_prompt.wav, or an answering
                         * machine's own greeting) finished -- continue into
                         * the beep, don't just drop back to dial tone like a
                         * normal clip. REC_VOICEMAIL bypasses the hook check
                         * for the same reason as the tone-return dispatch
                         * above -- no local human's hook state applies. */
                        if (s_line[e.line].rec_purpose == REC_VOICEMAIL || line_offhook(e.line)) {
                            start_record_beep(e.line);
                        } else {
                            enter_idle(e.line);
                        }
                    }
                    /* The generic code above waits CLIP_TAIL_MS before dial tone: after a coin, far less. */
                    if (s_line[e.line].coin_tail_until_us && s_line[e.line].state == TEL_PLAYING &&
                        s_line[e.line].tone_return_us > s_line[e.line].coin_tail_until_us &&
                        s_line[e.line].tone_return_state == TEL_DIALTONE)
                        s_line[e.line].tone_return_us = s_line[e.line].coin_held && !coin_needed(e.line)
                            ? esp_timer_get_time() + (int64_t)COIN_REDIAL_MS * 1000   /* then the held number */
                            : s_line[e.line].coin_tail_until_us;
                    break;
                case IN_REC_DONE: {
                    int l = e.line;
                    /* Tell Home Assistant what was recorded; diagnostics mic
                     * tests don't come through here. */
                    /* A message shorter than REC_MIN_MS (a hang-up, a click) is not kept. */
                    if (e.digit && (e.kind == REC_VOICEMAIL || e.kind == REC_ARCHIVE)) {
                        size_t sz = 0;
                        if (storage_where(s_line[l].rec_name, &sz) != STORAGE_WHERE_NONE && sz < 44 + REC_MIN_MS * REC_BYTES_PER_MS) {
                            storage_delete(s_line[l].rec_name);
                            activity_log("Line %d: message under %d s discarded", l + 1, REC_MIN_MS / 1000);
                            e.digit = 0;
                        }
                    }
                    if (e.digit && e.kind != REC_NONE) {
                        const char *kind = e.kind == REC_GREETING  ? "greeting"
                                         : e.kind == REC_VOICEMAIL ? "voicemail"
                                                                   : "message";
                        if (e.kind != REC_GREETING) note_new_message();
                        webhook_eventf("recording", l, "%s %s", kind, s_line[l].rec_name);
                    }
                    if (s_line[l].state != TEL_RECORDING) break; /* already moved on */
                    if (s_line[l].rec_purpose == REC_VOICEMAIL) {
                        int called = s_line[l].peer; /* local case only -- PEER_VOIP for the VoIP case */
                        if (s_line[l].am_bargein && called >= 0 && called < NLINES &&
                            line_offhook(called)) {
                            /* Local-peer barge-in (on_offhook()) stopped this
                             * recording mid-flight and is waiting for THIS
                             * teardown to actually finish before it's safe
                             * to bridge -- see am_active()'s doc comment. */
                            s_line[l].rec_purpose = REC_NONE;
                            s_line[l].am_bargein = false;
                            connect_bridge(called, l);
                        } else {
                            end_call(l); /* voip_hangup() for a VoIP peer; TEL_RINGING-peer cleanup for local */
                        }
                    } else if (line_offhook(l)) {
                        enter_dialtone(l);
                    } else {
                        enter_idle(l);
                    }
                    break;
                }
            }
        }

        int64_t now = esp_timer_get_time();
        for (int line = 0; line < NLINES_ACTIVE; line++) {
            /* Payphone: a call this line placed was answered (ringback or
             * dialing, then in a call), so the coins in the hopper are spent. */
            tel_state_t ts = s_line[line].state;
            if (ts == TEL_INCALL && ts != s_line[line].tick_state &&
                (s_line[line].tick_state == TEL_RINGBACK || s_line[line].tick_state == TEL_DIALING)) {
                s_line[line].answered = true;
                /* "Hold until hang-up" keeps them: the hang-up below collects them. */
                if (s_line[line].hopper_cents > 0 && payphone_cfg().coin_mode == PAYPHONE_COINS_ON_ANSWER) {
                    payphone_relay(line, PAYPHONE_COLLECT, s_line[line].hopper_cents, "call answered");
                    s_line[line].hopper_cents = 0;
                    s_line[line].hopper_n = 0;
                }
            }
            s_line[line].tick_state = ts;
            if (ts == TEL_RINGBACK && s_line[line].peer == PEER_VOIP && !s_line[line].pt_call &&
                !s_line[line].voip_rang && !s_line[line].voip_early && s_line[line].voip_ringback_at_us &&
                now >= s_line[line].voip_ringback_at_us) {
                /* Nothing from the far end yet: ring anyway, so the line
                 * doesn't sound dead. */
                s_line[line].voip_rang = true;
                audio_tx_tone(line, TONE_RINGBACK);
            }
            timer_tick(line, now);
            alarm_tick(line, now);
            cbk_tick(line, now);
            /* inter-digit timeout */
            if (s_line[line].dialing && s_line[line].sip_collect &&
                (now - s_line[line].last_digit_us) / 1000 >= dialplan_interdigit_ms()) {
                sip_send(line);
            } else if (s_line[line].dialing &&
                (now - s_line[line].last_digit_us) / 1000 >= dialplan_wait_ms(&s_line[line].coll)) {
                dialplan_set_bt_dialout(line == bt_companion_line() && bt_companion_active() &&
                                        bt_companion_can_dial());
                dialplan_action_t a = dialplan_timeout(&s_line[line].coll, line);
                s_line[line].dialing = false;
                if (a.kind != ACT_NONE) handle_action(line, &a);
            }
            /* Bluetooth music: it reaches the earpiece straight from the module, so the handset
             * joins it (no dial tone) while it plays, and goes back to dial tone a few seconds
             * after it stops (the gap between two tracks must not flip it). */
            if (line == bt_companion_line() && bt_companion_active() && line_offhook(line)) {
                bool music = bt_companion_music_playing();
                if (music) s_line[line].bt_music_seen_us = now;
                if (music && s_line[line].state == TEL_DIALTONE && s_line[line].coll.len == 0) {
                    activity_log("Line %d: the paired phone is playing audio: handset joins it", line + 1);
                    enter_bt_passthrough(line);
                    s_line[line].bt_music_pass = true;
                } else if (s_line[line].state == TEL_BT_PASSTHROUGH && s_line[line].bt_music_pass &&
                           !music && !bt_companion_call_live() &&
                           now - s_line[line].bt_music_seen_us > 5000000) {
                    activity_log("Line %d: the music stopped: dial tone", line + 1);
                    enter_dialtone(line);
                }
            }
            /* 1212: the forecast it waited for is in (or isn't coming). */
            if (s_line[line].wx_until_us) {
                if (s_line[line].state != TEL_PLAYING) {
                    s_line[line].wx_until_us = 0;
                } else if (now >= s_line[line].wx_until_us || !weather_fetching()) {
                    s_line[line].wx_until_us = 0;
                    weather_report(line);
                }
            }
            /* 744: the next Wi-Fi signal beep. */
            if (s_line[line].sig_meter) {
                if (s_line[line].state != TEL_PLAYING) {
                    s_line[line].sig_meter = false;
                } else if (now >= s_line[line].sig_end_us) {
                    s_line[line].sig_meter = false;
                    enter_dialtone(line);
                } else if (now >= s_line[line].sig_next_us) {
                    sig_meter_beep(line);
                    s_line[line].sig_next_us = now + SIG_METER_PERIOD_US;
                }
            }
            /* 6478, 863: the speaking clock starts each sentence on time, and gives up after ten minutes. */
            if (s_line[line].clk) {
                if (s_line[line].state != TEL_PLAYING) {
                    s_line[line].clk = false;
                    timeclock_stop(line);
                } else if (now >= s_line[line].clk_end_us) {
                    s_line[line].clk = false;
                    timeclock_stop(line);
                    play_persistent(line, TONE_OFFHOOK_ALERT, TEL_OFFHOOK_ALERT);
                } else {
                    timeclock_tick(line);
                }
            }
            /* Reading digits aloud: start the next clip when its pause is up. */
            if (s_line[line].seq && s_line[line].state == TEL_PLAYING &&
                !s_line[line].seq_playing && now >= s_line[line].seq_next_us) {
                char name[16];
                digit_clip_name(s_line[line].seq[s_line[line].seq_i], name, sizeof(name));
                bool last = s_line[line].seq_i + 1 >= strlen(s_line[line].seq);
                esp_err_t pe = last ? player_play_now(line, name, clip_done_cb, NULL)
                                    : player_play_chained(line, name, clip_done_cb, NULL);
                if (pe == ESP_OK) {
                    s_line[line].seq_playing = true;
                    s_line[line].seq_i++;
                } else if (pe == ESP_ERR_INVALID_STATE) {
                    s_line[line].seq_next_us = now + 20000;   /* the last clip is still winding down */
                } else {
                    ESP_LOGW(TAG, "line %d: can't read digit clip %s: %s", line, name, esp_err_to_name(pe));
                    s_line[line].seq = NULL;
                    play_transient(line, TONE_CONFIRM, 700, TEL_DIALTONE, TEL_DIALTONE);
                }
            }
            /* transient tone auto-return */
            if (s_line[line].tone_return_us &&
                now >= s_line[line].tone_return_us) {
                s_line[line].tone_return_us = 0;
                tel_state_t ret = s_line[line].tone_return_state;
                ESP_LOGI(TAG, "line %d: transient tone done, returning to %s",
                         line, telephony_state_name(ret));
                if (ret == TEL_DIALTONE && s_line[line].coin_held && !coin_needed(line)) coin_redial(line);
                else if (ret == TEL_DIALTONE) enter_dialtone(line);
                else if (ret == TEL_IDLE) enter_idle(line);
                else if (ret == TEL_REORDER && s_line[line].wrong_msg == 1) {
                    /* The intercept tone is done: the wrong-number message, then fast busy. */
                    s_line[line].wrong_msg = 0;
                    if (s_line[line].state == TEL_REORDER && line_offhook(line)) {
                        player_stop_and_wait(line, 150);   /* a digit readback may still be winding down */
                        audio_tx_silence(line);
                        if (play_clip_any_ext_ex(line, WRONG_NUMBER_CLIP, true) == ESP_OK) s_line[line].wrong_msg = 2;
                        else play_persistent(line, TONE_REORDER, TEL_REORDER);
                    }
                }
                else if (ret == TEL_REORDER) {
                    /* The quiet after the timer or alarm was set: still off-hook. */
                    if (s_line[line].state == TEL_REORDER) play_persistent(line, TONE_REORDER, TEL_REORDER);
                }
                else if (ret == TEL_TIMER_ENTRY) {
                    /* The stand-in beep for a missing timer prompt: stop it
                     * (it's a continuous tone) and keep waiting for digits. */
                    if (s_line[line].state == TEL_TIMER_ENTRY) audio_tx_silence(line);
                }
                else if (ret == TEL_RECORDING) {
                    /* The beep just finished -- which start_recording_*()
                     * runs depends on what this beep was actually for (see
                     * rec_purpose_t). REC_VOICEMAIL has no local human on
                     * this line to check hook state against (VoIP: nobody's
                     * physically holding the handset; local peer: this is
                     * the CALLED line, which never went off-hook at all --
                     * see auto_answer()), so it bypasses line_offhook()
                     * entirely, unlike REC_ARCHIVE/REC_GREETING which are
                     * always a real person recording from their own phone. */
                    rec_purpose_t purpose = s_line[line].rec_purpose;
                    if (purpose == REC_VOICEMAIL) {
                        int for_line = (s_line[line].peer == PEER_VOIP) ? line : s_line[line].peer;
                        start_recording_voicemail(line, for_line);
                    } else if (line_offhook(line)) {
                        if (purpose == REC_GREETING) start_recording_greeting(line);
                        else start_recording_archive(line);
                    } else {
                        enter_idle(line);
                    }
                }
            }
            /* Answering machine: after `cfg.rings` unanswered rings, auto-
             * answer. Gated per-line: cfg.enabled must be on for `line`
             * itself, and for a local-peer call cfg.other_line must also be
             * on (routing a family member's unanswered intercom call to
             * voicemail isn't obviously wanted, so it's opt-in separately
             * from VoIP auto-answer -- see board.h). Trigger condition is
             * "cfg.rings full cadence cycles have elapsed" -- simpler and
             * less ambiguous than counting rings-in-progress. During quiet
             * hours, start_ring() already substituted a synthetic
             * always-eligible/zero-rings cfg here, so this fires on the very
             * first tick after ringing "starts" -- see start_ring()'s doc
             * comment. */
            if (s_line[line].state == TEL_RINGING && s_line[line].ring_started_us) {
                board_am_cfg_t cfg = s_line[line].ring_am_cfg;
                /* Never for a Bluetooth call -- the paired phone has its own
                 * voicemail, and answering here would take its call away. */
                bool eligible = cfg.enabled && s_line[line].peer != PEER_BT &&
                    (s_line[line].peer == PEER_VOIP || cfg.other_line);
                if (eligible) {
                    uint16_t on_ms, off_ms;
                    ag1170_ring_cadence_ms(&on_ms, &off_ms);
                    int64_t cycle_us = (int64_t)(on_ms + off_ms) * 1000;
                    if (cycle_us > 0 &&
                        now - s_line[line].ring_started_us >= (int64_t)cfg.rings * cycle_us) {
                        auto_answer(line);
                    }
                }
            }
            /* Handset left off-hook on dial tone -> loud alert (board.h).
             * Gated on still being in DIALTONE, so the armed deadline is
             * self-invalidating: any transition out (dialing, a call, going
             * on-hook) simply stops it from ever being consulted, and coming
             * back to dial tone re-arms it in enter_dialtone(). */
            if (s_line[line].state == TEL_DIALTONE &&
                s_line[line].intercom_at_us &&
                now >= s_line[line].intercom_at_us) {
                s_line[line].intercom_at_us = 0;
                int other = 1 - line;
                if (other >= 0 && other < NLINES_ACTIVE) {
                    if (s_line[other].state == TEL_DIALTONE) {
                        /* Both handsets are up and idle: nobody needs to ring. */
                        ESP_LOGI(TAG, "intercom: line %d and line %d both off-hook, connecting", line, other);
                        audio_tx_silence(other);
                        connect_bridge(line, other);
                    } else {
                        ESP_LOGI(TAG, "intercom: line %d rings line %d", line, other);
                        start_local_call_ex(line, other, FX_NORMAL, true);
                    }
                }
            }
            /* Payphone: repeat the "please deposit" message; after the off-hook
             * alert's delay with no coin, sound the alert as dial tone would. */
            if (s_line[line].state == TEL_COIN_WAIT) {
                if (s_line[line].coin_alert_us && now >= s_line[line].coin_alert_us) {
                    coin_wait_end(line);
                    ESP_LOGI(TAG, "line %d: off-hook too long waiting for a coin -- alert tone", line);
                    play_persistent(line, TONE_OFFHOOK_ALERT, TEL_OFFHOOK_ALERT);
                } else if (s_line[line].coin_next_us && now >= s_line[line].coin_next_us) {
                    coin_prompt(line);
                }
            }
            if ((s_line[line].state == TEL_DIALTONE ||
                 (s_line[line].state == TEL_REORDER && s_line[line].pt_reorder)) &&
                s_line[line].offhook_alert_at_us &&
                now >= s_line[line].offhook_alert_at_us) {
                s_line[line].offhook_alert_at_us = 0;
                ESP_LOGI(TAG, "line %d: off-hook too long on dial tone -- alert tone", line);
                play_persistent(line, TONE_OFFHOOK_ALERT, TEL_OFFHOOK_ALERT);
            }
        }
        vTaskDelay(tick);
    }
}

void telephony_resume_dialtone(int line)
{
    if (line >= 0 && line < NLINES_ACTIVE && s_line[line].state == TEL_DIALTONE) enter_dialtone(line);
}

/* ---- doorbell ring (telephony_bell) ---- */
static esp_timer_handle_t s_bell_timer[NLINES];

static void bell_stop_cb(void *arg)
{
    int line = (int)(intptr_t)arg;
    /* A real incoming call that started while the bell rang owns the bell
     * now: its own answer/cancel path stops it. */
    if (s_line[line].state != TEL_RINGING) ag1170_ring_stop(line);
}

/* Rings for `ms` with the cadence given (on_ms 0 = the line's normal one). */
static esp_err_t bell_ring(int line, uint32_t ms, uint16_t on_ms, uint16_t off_ms, bool respect_quiet)
{
    if (line < 0 || line >= NLINES_ACTIVE || line >= board_hw_config_get().num_lines)
        return ESP_ERR_INVALID_ARG;
    if (respect_quiet && board_quiet_hours_active()) return ESP_ERR_NOT_ALLOWED;
    if (line_offhook(line) || s_line[line].state != TEL_IDLE) return ESP_ERR_INVALID_STATE;
    if (!s_bell_timer[line]) {
        const esp_timer_create_args_t a = { .callback = bell_stop_cb, .arg = (void *)(intptr_t)line,
                                            .name = "bell" };
        esp_err_t err = esp_timer_create(&a, &s_bell_timer[line]);
        if (err != ESP_OK) return err;
    }
    esp_timer_stop(s_bell_timer[line]);
    ag1170_ring_start_cadence(line, on_ms, off_ms);
    return esp_timer_start_once(s_bell_timer[line], (uint64_t)ms * 1000);
}

esp_err_t telephony_bell(int line, int secs, bool respect_quiet)
{
    if (secs < 1) secs = 1;
    if (secs > 15) secs = 15;
    return bell_ring(line, (uint32_t)secs * 1000, 0, 0, respect_quiet);
}

/* Ends with the last burst: no trailing pause. */
uint32_t telephony_ring_pattern_ms(board_ring_pattern_t p)
{
    if (p.count < 1) p.count = 1;
    return (uint32_t)p.count * p.on_ms + (uint32_t)(p.count - 1) * p.off_ms;
}

esp_err_t telephony_bell_pattern(int line, board_ring_pattern_t p, bool respect_quiet)
{
    if (p.on_ms == 0) return ESP_ERR_INVALID_ARG;
    return bell_ring(line, telephony_ring_pattern_ms(p), p.on_ms, p.off_ms, respect_quiet);
}

/* ---- ring frequency test (telephony_ring_test_*) ---- */
/* The frequencies party-line selective ringers were built for: the harmonic
 * (16, 25, 33, 50, 66), decimonic (20, 30, 40, 50, 60) and synchromonic
 * (16, 30, 42, 54, 66) series. */
static const uint8_t RING_TEST_HZ[] = { 16, 20, 25, 30, 33, 40, 42, 50, 54, 60, 66 };
#define RING_TEST_STEPS   (int)(sizeof(RING_TEST_HZ) / sizeof(RING_TEST_HZ[0]))
#define RING_TEST_ON_US   3000000
#define RING_TEST_GAP_US  2000000
#define RING_TEST_ONE_US  5000000

static esp_timer_handle_t s_rt_timer;
static volatile int  s_rt_line = -1;
static volatile int  s_rt_hz;
static volatile int  s_rt_step;
static volatile bool s_rt_sweep;
static volatile bool s_rt_ringing;

static void ring_test_cb(void *arg)
{
    int line = s_rt_line;
    if (line < 0) return;
    /* A lifted handset has already stopped the ring, and a call that started
     * ringing owns the bell now: just end the test. */
    if (line_offhook(line) || s_line[line].state != TEL_IDLE) {
        s_rt_ringing = false;
        s_rt_line = -1;
        return;
    }
    if (s_rt_ringing) {
        ag1170_ring_stop(line);
        s_rt_ringing = false;
        if (!s_rt_sweep || s_rt_step + 1 >= RING_TEST_STEPS) {
            s_rt_line = -1;
            return;
        }
        esp_timer_start_once(s_rt_timer, RING_TEST_GAP_US);
        return;
    }
    s_rt_step++;
    s_rt_hz = RING_TEST_HZ[s_rt_step];
    s_rt_ringing = true;
    ag1170_ring_start_test(line, (uint16_t)s_rt_hz);
    ESP_LOGI(TAG, "ring test line %d: %d Hz (%d of %d)", line, s_rt_hz, s_rt_step + 1, RING_TEST_STEPS);
    esp_timer_start_once(s_rt_timer, RING_TEST_ON_US);
}

void telephony_ring_test_stop(void)
{
    int line = s_rt_line;
    if (line < 0) return;
    if (s_rt_timer) esp_timer_stop(s_rt_timer);
    s_rt_line = -1;
    s_rt_ringing = false;
    if (s_line[line].state == TEL_IDLE) ag1170_ring_stop(line);
}

esp_err_t telephony_ring_test_start(int line, int hz)
{
    if (line < 0 || line >= NLINES_ACTIVE || line >= board_hw_config_get().num_lines)
        return ESP_ERR_INVALID_ARG;
    if (hz != 0 && (hz < RING_TEST_HZ[0] || hz > RING_TEST_HZ[RING_TEST_STEPS - 1]))
        return ESP_ERR_INVALID_ARG;
    if (line_offhook(line) || s_line[line].state != TEL_IDLE) return ESP_ERR_INVALID_STATE;
    telephony_ring_test_stop();
    if (!s_rt_timer) {
        const esp_timer_create_args_t a = { .callback = ring_test_cb, .name = "ringtest" };
        esp_err_t err = esp_timer_create(&a, &s_rt_timer);
        if (err != ESP_OK) return err;
    }
    if (s_bell_timer[line]) esp_timer_stop(s_bell_timer[line]);
    s_rt_sweep = (hz == 0);
    s_rt_step = 0;
    s_rt_hz = s_rt_sweep ? RING_TEST_HZ[0] : hz;
    s_rt_ringing = true;
    s_rt_line = line;
    ag1170_ring_start_test(line, (uint16_t)s_rt_hz);
    ESP_LOGI(TAG, "ring test line %d: %d Hz%s", line, s_rt_hz, s_rt_sweep ? " (1 of the sweep)" : "");
    return esp_timer_start_once(s_rt_timer, s_rt_sweep ? RING_TEST_ON_US : RING_TEST_ONE_US);
}

telephony_ring_test_status_t telephony_ring_test_status(void)
{
    return (telephony_ring_test_status_t){
        .active = s_rt_line >= 0, .ringing = s_rt_ringing, .sweep = s_rt_sweep,
        .hz = s_rt_hz, .step = s_rt_step + 1, .steps = RING_TEST_STEPS,
    };
}

int telephony_ring_test_freqs(const uint8_t **list)
{
    *list = RING_TEST_HZ;
    return RING_TEST_STEPS;
}

/* ---- touch-tone test (telephony_dtmf_test_*) ---- */
#define DT_TIMEOUT_US  (6 * 60 * 1000000LL) /* in case the page is closed with the handset up */
#define DT_REPORT_NAME "dtmf_report.txt"

static volatile telephony_dtmf_test_state_t s_dt_state = TEL_DTMF_TEST_IDLE;
static volatile bool s_dt_stop;
static volatile bool s_dt_report_saved;
static int s_dt_result_line;
static dtmf_test_result_t s_dt_result;

typedef struct {
    size_t n;
    storage_writer_t *w;
    bool failed;
} dt_out_t;

static void dt_out(void *ctx, const char *text, size_t len)
{
    dt_out_t *o = ctx;
    o->n += len;
    if (o->w && !o->failed && storage_write_chunk(o->w, text, len) != ESP_OK) o->failed = true;
}

static bool dt_save_report(const dtmf_test_capture_t *cap)
{
    char hw[64], name[40], header[448];
    board_hardware_str(hw, sizeof(hw));
    board_name_get(name, sizeof(name));
    const esp_app_desc_t *app = esp_app_get_description();
    board_hw_config_t cfg = board_hw_config_get();
    snprintf(header, sizeof(header),
             "firmware: %s\nbuilt: %s %s\nesp_idf: %s\nboard_name: %s\nboard_image: %s\nhardware: %s\n"
             "lines: %d\nmicrosd: %s\nline: %d\nearpiece_level: %u (0 = default)\nuptime_s: %lld\nfree_heap: %u\n",
             app->version, app->date, app->time, app->idf_ver, name, BOARD_IMAGE_ID, hw,
             cfg.num_lines, cfg.has_microsd ? "yes" : "no", s_dt_result_line,
             (unsigned)board_speaker_volume_get(s_dt_result_line, 0),
             (long long)(esp_timer_get_time() / 1000000), (unsigned)esp_get_free_heap_size());
    dt_out_t count = { 0 };
    dtmf_test_report(cap, &s_dt_result, header, dt_out, &count);

    storage_delete(DT_REPORT_NAME);
    /* A write that doesn't fit evicts the oldest files: never a recording for this. */
    size_t cap_b = storage_cap_bytes(), used = storage_used_bytes();
    if (cap_b < used || cap_b - used < count.n + 16384) {
        ESP_LOGW(TAG, "touch-tone test: no room for the %u byte report", (unsigned)count.n);
        return false;
    }
    storage_writer_t w;
    if (storage_write_begin(DT_REPORT_NAME, count.n, &w) != ESP_OK) return false;
    dt_out_t o = { .w = &w };
    dtmf_test_report(cap, &s_dt_result, header, dt_out, &o);
    if (o.failed) { storage_write_abort(&w); return false; }
    return storage_write_end(&w) == ESP_OK;
}

static void dt_task(void *arg)
{
    int line = (int)(intptr_t)arg;
    dtmf_test_capture_t *cap = s_dt_cap;
    int64_t deadline = esp_timer_get_time() + DT_TIMEOUT_US;
    while (cap->phase != DTMF_TEST_FINISHED && !s_dt_stop &&
           s_line[line].state == TEL_DIALTONE && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    bool finished = cap->phase == DTMF_TEST_FINISHED;

    dtmf_detector_set_capture(&s_line[line].det, NULL, NULL, NULL);
    s_dt_cap = NULL;
    s_dt_line = -1;
    vTaskDelay(pdMS_TO_TICKS(40)); /* lets a frame in the audio task finish with the capture */
    telephony_resume_dialtone(line);

    if (finished) {
        s_dt_state = TEL_DTMF_TEST_ANALYZING;
        s_dt_result_line = line;
        dtmf_tuning_t cur = telephony_dtmf_tuning(line);
        dtmf_test_analyze(cap, &cur, &s_dt_result);
        s_dt_report_saved = dt_save_report(cap);
        ESP_LOGI(TAG, "touch-tone test line %d: verdict %d, %d keys tested, %d still poor, report %s",
                 line, s_dt_result.verdict, s_dt_result.tested, s_dt_result.poor_rec,
                 s_dt_report_saved ? "saved" : "not saved");
    }
    free(cap);
    s_dt_state = finished ? TEL_DTMF_TEST_DONE : TEL_DTMF_TEST_STOPPED;
    vTaskDelete(NULL);
}

esp_err_t telephony_dtmf_test_start(int line)
{
    if (line < 0 || line >= NLINES_ACTIVE || line >= board_hw_config_get().num_lines)
        return ESP_ERR_INVALID_ARG;
    if (s_dt_state == TEL_DTMF_TEST_RUNNING || s_dt_state == TEL_DTMF_TEST_ANALYZING || s_pt_cap)
        return ESP_ERR_INVALID_STATE;
    if (s_line[line].state != TEL_DIALTONE) return ESP_ERR_INVALID_STATE;
    dtmf_test_capture_t *cap = malloc(sizeof(*cap));
    if (!cap) return ESP_ERR_NO_MEM;
    dtmf_test_init(cap);
    s_dt_stop = false;
    s_dt_report_saved = false;
    /* The dial tone would drown the keys, and neither timer applies now. */
    s_line[line].offhook_alert_at_us = 0;
    s_line[line].intercom_at_us = 0;
    audio_tx_silence(line);
    s_dt_cap = cap;
    s_dt_line = line;
    s_dt_state = TEL_DTMF_TEST_RUNNING;
    dtmf_detector_set_capture(&s_line[line].det, dtmf_test_on_window, dtmf_test_on_sample, cap);
    if (xTaskCreate(dt_task, "dtmf_test", 5120, (void *)(intptr_t)line, 3, NULL) != pdPASS) {
        dtmf_detector_set_capture(&s_line[line].det, NULL, NULL, NULL);
        s_dt_cap = NULL;
        s_dt_line = -1;
        s_dt_state = TEL_DTMF_TEST_IDLE;
        vTaskDelay(pdMS_TO_TICKS(40));
        telephony_resume_dialtone(line);
        free(cap);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "touch-tone test line %d started", line);
    return ESP_OK;
}

void telephony_dtmf_test_skip(void)
{
    dtmf_test_capture_t *cap = s_dt_cap;
    if (cap) cap->skip = true;
}

void telephony_dtmf_test_stop(void)
{
    if (s_dt_state == TEL_DTMF_TEST_RUNNING) s_dt_stop = true;
}

telephony_dtmf_test_status_t telephony_dtmf_test_status(void)
{
    telephony_dtmf_test_status_t st = { .state = s_dt_state, .total = DTMF_TEST_KEYS,
                                        .report_saved = s_dt_report_saved };
    dtmf_test_capture_t *cap = s_dt_cap;
    if (cap) {
        st.line = s_dt_line;
        st.idx = cap->idx;
        st.key = dtmf_test_key(st.idx);
        st.phase = cap->phase;
    } else {
        st.line = s_dt_result_line;
    }
    return st;
}

const dtmf_test_result_t *telephony_dtmf_test_result(void)
{
    return s_dt_state == TEL_DTMF_TEST_DONE ? &s_dt_result : NULL;
}

const char *telephony_dtmf_test_report_name(void)
{
    return DT_REPORT_NAME;
}

/* ---- rotary dial test (telephony_pulse_test_*) ---- */
#define PT_TIMEOUT_US (4 * 60 * 1000000LL) /* in case the page is closed with the handset up */

static volatile telephony_pulse_test_state_t s_pt_state = TEL_PULSE_TEST_IDLE;
static volatile bool s_pt_stop;
static int64_t s_pt_deadline_us;
static int s_pt_result_line;
static pulse_test_result_t s_pt_result;

/* From the line task, 1 ms: just stores the edge. */
static void pt_edge(int line, int level, uint32_t held_ms, void *ctx)
{
    (void)ctx;
    pulse_test_capture_t *cap = s_pt_cap;
    if (cap && line == s_pt_line) pulse_test_on_level(cap, level, held_ms, (uint32_t)(esp_timer_get_time() / 1000));
}

/* On the phone logic's task, every pass while a test runs: steps it on, and ends it. */
static void pt_tick(void)
{
    pulse_test_capture_t *cap = s_pt_cap;
    int line = s_pt_line;
    int64_t now = esp_timer_get_time();
    pulse_test_tick(cap, (uint32_t)(now / 1000));
    bool finished = cap->idx >= PULSE_TEST_STEPS;
    if (!finished && !s_pt_stop && s_line[line].state == TEL_DIALTONE && now < s_pt_deadline_us) return;

    ag1170_set_edge_cb(NULL, NULL);
    s_pt_cap = NULL;
    vTaskDelay(pdMS_TO_TICKS(5));   /* lets the line task finish an edge it has already started on */
    if (finished) {
        pulse_timing_t cur = ag1170_pulse_timing(line);
        s_pt_result_line = line;
        pulse_test_analyze(cap, &cur, &s_pt_result);
        const pulse_test_result_t *r = &s_pt_result;
        ESP_LOGI(TAG, "rotary dial test line %d: verdict %d, %d of %d digits good, breaks %u-%u ms, makes %u-%u ms, "
                      "%u.%u pulses/s, bounce up to %u ms; recommends %u-%u ms, digit ends after %u ms",
                 line, r->verdict, r->good_steps, PULSE_TEST_STEPS, r->break_min, r->break_max, r->make_min,
                 r->make_max, r->pps10 / 10, r->pps10 % 10, r->bounce_max, r->recommended.min_ms,
                 r->recommended.max_ms, r->recommended.gap_ms);
    }
    free(cap);
    s_pt_line = -1;   /* after the dial has come to rest: its last digit was still the test's */
    telephony_resume_dialtone(line);
    s_pt_state = finished ? TEL_PULSE_TEST_DONE : TEL_PULSE_TEST_STOPPED;
}

esp_err_t telephony_pulse_test_start(int line)
{
    if (line < 0 || line >= NLINES_ACTIVE || line >= board_hw_config_get().num_lines)
        return ESP_ERR_INVALID_ARG;
    if (s_pt_cap || s_dt_state == TEL_DTMF_TEST_RUNNING || s_dt_state == TEL_DTMF_TEST_ANALYZING)
        return ESP_ERR_INVALID_STATE;
    if (s_line[line].state != TEL_DIALTONE) return ESP_ERR_INVALID_STATE;
    pulse_test_capture_t *cap = malloc(sizeof(*cap));
    if (!cap) return ESP_ERR_NO_MEM;
    pulse_test_init(cap);
    cap->closed_at_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_pt_stop = false;
    s_pt_deadline_us = esp_timer_get_time() + PT_TIMEOUT_US;
    /* No dial tone to break, and neither timer applies now. */
    s_line[line].offhook_alert_at_us = 0;
    s_line[line].intercom_at_us = 0;
    audio_tx_silence(line);
    s_pt_line = line;
    s_pt_state = TEL_PULSE_TEST_RUNNING;
    s_pt_cap = cap;
    ag1170_set_edge_cb(pt_edge, NULL);
    ESP_LOGI(TAG, "rotary dial test line %d started", line);
    return ESP_OK;
}

void telephony_pulse_test_skip(void)
{
    pulse_test_capture_t *cap = s_pt_cap;
    if (cap) cap->skip = true;
}

void telephony_pulse_test_stop(void)
{
    if (s_pt_cap) s_pt_stop = true;
}

telephony_pulse_test_status_t telephony_pulse_test_status(void)
{
    telephony_pulse_test_status_t st = { .state = s_pt_state, .total = PULSE_TEST_STEPS, .line = s_pt_result_line };
    pulse_test_capture_t *cap = s_pt_cap;
    if (cap) {
        st.line = s_pt_line;
        st.idx = cap->idx < PULSE_TEST_STEPS ? cap->idx : PULSE_TEST_STEPS - 1;
        st.digit = pulse_test_digit(st.idx);
    }
    return st;
}

const pulse_test_result_t *telephony_pulse_test_result(void)
{
    return s_pt_state == TEL_PULSE_TEST_DONE ? &s_pt_result : NULL;
}

esp_err_t telephony_pulse_timing_set(int line, const pulse_timing_t *t)
{
    if (line < 0 || line >= NLINES_ACTIVE || (t && !pulse_timing_valid(t))) return ESP_ERR_INVALID_ARG;
    esp_err_t err = t ? board_pulse_timing_set(line, t, sizeof(*t)) : board_pulse_timing_set(line, NULL, 0);
    if (err != ESP_OK) return err;
    ag1170_set_pulse_timing(line, t);
    if (t) ESP_LOGI(TAG, "line %d: dial pulses %u-%u ms, digit ends after %u ms", line, t->min_ms, t->max_ms, t->gap_ms);
    else   ESP_LOGI(TAG, "line %d: dial pulse limits back to standard", line);
    return ESP_OK;
}

dtmf_tuning_t telephony_dtmf_tuning(int line)
{
    if (line < 0 || line >= NLINES_ACTIVE) return DTMF_TUNING_DEFAULT;
    return s_line[line].det.tuning;
}

esp_err_t telephony_dtmf_tuning_set(int line, const dtmf_tuning_t *t)
{
    if (line < 0 || line >= NLINES_ACTIVE) return ESP_ERR_INVALID_ARG;
    const dtmf_tuning_t std = DTMF_TUNING_DEFAULT;
    esp_err_t err = t ? board_dtmf_tuning_set(line, t, sizeof(*t)) : board_dtmf_tuning_set(line, NULL, 0);
    if (err != ESP_OK) return err;
    dtmf_detector_set_tuning(&s_line[line].det, t ? t : &std);
    ESP_LOGI(TAG, "line %d: touch-tone limits %s", line, t ? "tuned" : "back to standard");
    return ESP_OK;
}

/* ---- message waiting ---- */
#define MSG_NVS_NS  "telmsg"
static volatile int s_new_msgs = -1;   /* -1 = not loaded yet */

static void msgs_save(int n)
{
    nvs_handle_t h;
    if (nvs_open(MSG_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u16(h, "new", (uint16_t)n) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

int telephony_new_messages(void)
{
    if (s_new_msgs < 0) {
        uint16_t v = 0;
        nvs_handle_t h;
        if (nvs_open(MSG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
            nvs_get_u16(h, "new", &v);
            nvs_close(h);
        }
        s_new_msgs = v;
    }
    return s_new_msgs;
}

void telephony_messages_seen(void)
{
    if (telephony_new_messages() == 0) return;
    s_new_msgs = 0;
    msgs_save(0);
}

static void note_new_message(void)
{
    int n = telephony_new_messages();
    if (n < 999) n++;
    s_new_msgs = n;
    msgs_save(n);
}

esp_err_t telephony_start(void)
{
    s_q = xQueueCreate(32, sizeof(in_evt_t));
    if (!s_q) return ESP_ERR_NO_MEM;

    dialplan_init();
    fx_keys_load();

    for (int line = 0; line < NLINES; line++) {
        memset(&s_line[line], 0, sizeof(s_line[line]));
        s_line[line].state = TEL_IDLE;
        s_line[line].peer = PEER_NONE;
    }
    /* Alarms set before the last restart. */
    {
        nvs_handle_t h;
        if (nvs_open(ALARM_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
            for (int line = 0; line < NLINES; line++) {
                int64_t at = 0;
                nvs_get_i64(h, line ? "a1" : "a0", &at);
                s_line[line].alarm_at = (time_t)at;
            }
            nvs_close(h);
        }
    }
    /* DTMF detector + RX tap only for lines that actually exist. */
    for (int line = 0; line < NLINES_ACTIVE; line++) {
        dtmf_detector_init(&s_line[line].det, audio_sample_rate());
        s_line[line].coin_bells = false;
        coin_tone_init(&s_line[line].coin.tone, audio_sample_rate());
        dtmf_tuning_t tuning;
        if (board_dtmf_tuning_get(line, &tuning, sizeof(tuning))) {
            dtmf_detector_set_tuning(&s_line[line].det, &tuning);
            ESP_LOGI(TAG, "line %d: tuned touch-tone limits", line);
        }
        audio_set_rx_tap(line, dtmf_tap, NULL);
    }

    ag1170_set_event_cb(ag_cb, NULL);
    bt_companion_set_call_cb(bt_call_cb, NULL);
    voip_init(voip_cb, NULL);

    /* Was 4096 -- confirmed live via a "Stack protection fault" panic in this
     * task the first time 211's new record-prompt path called into
     * player_play() from here (player.c's own lookup arrays are heap now,
     * not stack, but this task's other call chains -- storage/dialplan/audio
     * -- were clearly already close to the edge). Headroom, not exact
     * measurement. */
    BaseType_t ok = xTaskCreate(fsm_task, "tel_fsm", 6144, NULL, 5, &s_fsm_task);
    if (ok != pdPASS) return ESP_FAIL;

    ESP_LOGI(TAG, "telephony started (%d line%s serviced)", NLINES_ACTIVE,
             NLINES_ACTIVE == 1 ? "" : "s");
    return ESP_OK;
}

/* ---- test/verification injection (host DVT harness) ---- */
void telephony_test_set_enabled(bool on)
{
    if (on == s_test_enabled) return;
    /* Entering: every handset counts as down until one is injected, so a line whose real handset is up hangs up.
     * Leaving: each line goes back to what its real handset says. Either way the FSM hears about the change. */
    s_test_enabled = on;
    for (int i = 0; i < NLINES_ACTIVE; i++) {
        bool real = ag1170_is_offhook(i);
        bool was = on ? real : s_test_offhook[i];
        bool now = on ? false : real;
        s_test_offhook[i] = false;
        if (was != now) {
            in_evt_t e = { .line = i, .type = now ? IN_OFFHOOK : IN_ONHOOK, .digit = 0 };
            post_event(&e, 50);
        }
    }
    ESP_LOGW(TAG, "TEST MODE %s%s", on ? "ENABLED" : "disabled",
             on ? " (hook/digit injection active)" : "");
}

bool telephony_test_enabled(void)
{
    return s_test_enabled;
}

esp_err_t telephony_test_hook(int line, bool offhook)
{
    if (!s_test_enabled) return ESP_ERR_INVALID_STATE;
    if (line < 0 || line >= NLINES_ACTIVE) return ESP_ERR_INVALID_ARG;
    s_test_offhook[line] = offhook;          /* shadow the SLIC before the FSM sees it */
    in_evt_t e = { .line = line, .type = offhook ? IN_OFFHOOK : IN_ONHOOK, .digit = 0 };
    return (xQueueSend(s_q, &e, pdMS_TO_TICKS(50)) == pdTRUE) ? ESP_OK : ESP_FAIL;
}

esp_err_t telephony_test_digit(int line, char digit)
{
    if (!s_test_enabled) return ESP_ERR_INVALID_STATE;
    if (line < 0 || line >= NLINES_ACTIVE) return ESP_ERR_INVALID_ARG;
    if ((digit < '0' || digit > '9') && digit != '*' && digit != '#') return ESP_ERR_INVALID_ARG;
    in_evt_t e = { .line = line, .type = IN_DIGIT, .digit = digit };
    return (xQueueSend(s_q, &e, pdMS_TO_TICKS(50)) == pdTRUE) ? ESP_OK : ESP_FAIL;
}

esp_err_t telephony_coin_inject(int line, int cents, payphone_src_t src)
{
    if (line < 0 || line >= NLINES_ACTIVE) return ESP_ERR_INVALID_ARG;
    if (cents < 1 || cents > 100) return ESP_ERR_INVALID_ARG;
    if (!payphone_on_line(line) || !s_q) return ESP_ERR_INVALID_STATE;
    in_evt_t e = { .line = line, .type = IN_COIN, .digit = (char)cents, .kind = src };
    return xQueueSend(s_q, &e, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

int telephony_credit(int line)
{
    return (line >= 0 && line < NLINES) ? s_line[line].credit_cents : 0;
}
