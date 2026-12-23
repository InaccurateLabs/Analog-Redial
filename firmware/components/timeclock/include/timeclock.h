/*
 * timeclock.h -- the speaking clock, on a phone line: dial 6478 (NIST) for the WWV style, 863 (TOD) for the old
 * telephone clock, and hear the time until the handset goes down (the telephony FSM ends it after ten minutes
 * with the off-hook tone). The tones and wording are clk_sched.h.
 *
 * The ticks, beeps and background tones are mixed into the line's output by an audio overlay
 * (audio_set_tx_overlay()), timed to the wall clock (SNTP), so they land on real seconds whatever the voice is
 * doing. The voice is clips of the weather voice pack (weather.h: numbers 0-59, "hours", "Pacific"...) played
 * with player_play_segments(), started so that it ends just before the next beep. Without the pack's clock
 * words (a pack made before the clock) the clock runs without the voice.
 *
 * Memory: about 0.8 KB of heap per running clock (the clip table and the plan), freed when it stops.
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "clk_sched.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the clock on `line`. ESP_ERR_INVALID_STATE: the board's clock isn't set yet (no Wi-Fi time);
 * ESP_ERR_NO_MEM. The line's own source should be silent; the voice and tones are added to it. */
esp_err_t timeclock_start(int line, clk_style_t style);

/* Stops it and any sentence still playing. Safe to call when it isn't running. */
void timeclock_stop(int line);

bool timeclock_active(int line);

/* True if the voice pack has every word the clock needs. */
bool timeclock_voice_ready(int line);

/* Call every FSM tick (10 ms) while it runs: starts each sentence at its moment. */
void timeclock_tick(int line);

#ifdef __cplusplus
}
#endif
