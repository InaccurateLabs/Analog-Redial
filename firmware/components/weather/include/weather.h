/*
 * weather.h -- the weather report: dial 1212 to hear the forecast.
 *
 * The forecast comes from Open-Meteo (free, no key) for one saved place, picked
 * on the Dial Codes tab by name. While the report is on, the board fetches it
 * once an hour, so a call plays at once.
 *
 * The speech is a voice pack: every number and phrase the report uses, spoken
 * once (firmware/bringup/gen_weather_pack.py), in one WAV the board downloads
 * from the project's GitHub (WEATHER_PACK_BASE) and keeps in storage as
 * WEATHER_PACK_NAME. Its "wxix" chunk says where each clip starts; a report is
 * a list of those pieces, played as one clip (player_play_segments()).
 * About 1 MB: internal flash on a 16 MB board, a microSD card otherwise. The speaking clock (timeclock.h) plays
 * its words from the same pack.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"
#include "player.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WEATHER_PACK_NAME "weather_en.pak"
#define WEATHER_PACK_BASE "https://raw.githubusercontent.com/InaccurateLabs/Analog-Redial/main/firmware/assets/weather/"
#define WEATHER_PLACE_MAX 64

/* What the report includes (weather_cfg_t.parts). */
#define WEATHER_PART_NOW      0x01   /* "Right now, partly cloudy, and 58 degrees." */
#define WEATHER_PART_TODAY    0x02   /* today's high, low and chance of rain (evenings: tonight's low) */
#define WEATHER_PART_TOMORROW 0x04   /* tomorrow's */

typedef struct {
    bool    enabled;
    char    place[WEATHER_PLACE_MAX];   /* as shown, e.g. "Berkeley, California, United States" */
    double  lat, lon;                   /* both 0 = no place picked yet */
    bool    celsius;
    uint8_t parts;
} weather_cfg_t;

typedef enum {
    WEATHER_PACK_MISSING = 0,
    WEATHER_PACK_READY,
    WEATHER_PACK_INSTALLING,
} weather_pack_state_t;

typedef struct {
    weather_pack_state_t pack;
    uint32_t pack_bytes;        /* installed size, or the size being downloaded */
    uint32_t pack_done;         /* bytes downloaded so far while installing */
    bool     pack_on_sd;
    bool     pack_no_clock;  /* an older pack without the speaking clock's words: download again */
    char     pack_lang[4];      /* the installed pack's language, "en" unless it says otherwise */
    char     pack_msg[112];     /* the last install's result, "" if none */
    bool     have_forecast;
    time_t   fetched;           /* wall-clock time of the forecast held, 0 = none */
    char     fetch_msg[112];    /* the last fetch's error, "" after a good one */
} weather_status_t;

void weather_init(void);

weather_cfg_t weather_cfg(void);
/* Saves to NVS; a new place or units fetches the forecast again. */
esp_err_t weather_set_cfg(const weather_cfg_t *c);

weather_status_t weather_status(void);

/* NULL if the pack can be stored on this board now, else why not. */
const char *weather_pack_blocker(void);
/* Starts downloading the voice pack in the background (status shows progress).
 * `base` NULL = WEATHER_PACK_BASE; another base (console, testing) must end in "/". */
esp_err_t weather_install(const char *base);
/* The web server's pause and resume (webui_pause/webui_resume): the voice pack download stops the server
 * when memory is too short for the download otherwise, as the nightly update does. */
void weather_set_web_hooks(bool (*pause)(void), bool (*resume)(void));
/* True while a phone is in use: the scheduled forecast waits (dialing 1212 still fetches one). */
void weather_set_busy_hook(bool (*busy)(void));
esp_err_t weather_remove_pack(void);
/* Looks again whether the pack file is there (the Storage tab can delete it): cheap, for the weather card. */
void weather_pack_recheck(void);
/* True if the pack's version of the built-in prompt `name` ("operator.wav") is what plays, in the pack's
 * language: the board has no copy of its own, or one a speech server spoke in another language. */
bool weather_pack_speaks(const char *name);
void weather_pack_changed(void);   /* the pack file was written by something else: check it again */

/* Fetches the forecast now, in the background. */
void weather_refresh(void);

/* No recent forecast to read out: starts fetching one and returns true. False if there is one, or it can't
 * start or be played (no voice pack). weather_fetching() then says whether it's still on its way. */
bool weather_fetch_needed(void);
bool weather_fetching(void);

/* What the report would say right now, as text (web UI, console). */
/* `sep` goes between its phrases ("with a high of 57" is one): a space, or a mark to split it by. */
size_t weather_report_text(char *buf, size_t cap, char sep);

/* Calls fn(name, offset, length, ctx) for every clip in the installed voice pack, one read of its index, so
 * another feature (the speaking clock) can keep the few clips it uses and play them with
 * player_play_segments() on WEATHER_PACK_NAME. Stops early if fn returns false. ESP_ERR_NOT_FOUND without a pack. */
typedef bool (*weather_pack_scan_fn)(const char *name, uint32_t off, uint32_t len, void *ctx);
/* How many bytes of a clip in the installed pack are one millisecond of sound. */
uint32_t weather_pack_bytes_per_ms(void);
esp_err_t weather_pack_scan(weather_pack_scan_fn fn, void *ctx);

/* Plays the report on `line` (one playback; done_cb when it ends). Without a
 * recent forecast it plays the pack's "isn't available" message and fetches
 * one. ESP_ERR_NOT_FOUND without a voice pack. */
esp_err_t weather_play(int line, player_done_cb_t done_cb, void *ctx);

#ifdef __cplusplus
}
#endif
