/* phrases.h -- phrase lists (Settings -> Games): dial a list's code and hear
 * its next phrase. Two lists, List 1 (starts with magic 8-ball answers, random)
 * and List 2 (three sample fortunes); use them for fortunes, charades,
 * compliments, words of encouragement.
 *
 * Each list has a name, a dial code and a mode: in order (loops back to the
 * start after the last phrase, and remembers its place through a restart) or
 * random (every phrase once before any repeats). Each phrase is a line of
 * text and a WAV made from it by the provisioner's text-to-speech (speech.h),
 * stored as ph_<id>.wav. The id stays with the text, so editing the list only
 * re-makes the lines that changed.
 *
 * Kept small in memory: the texts live in a hidden file per list
 * (".phr<n>.txt", one "id<TAB>text" line each) and are read only to show the
 * page or make audio; RAM holds the ids. Names, codes, modes and the place in
 * the list are in NVS.
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PHRASES_LISTS     2
#define PHRASES_MAX       200   /* phrases per list */
#define PHRASE_TEXT_MAX   160   /* characters per phrase, with the NUL */
#define PHRASES_NAME_MAX  32

typedef struct {
    char name[PHRASES_NAME_MAX];
    char code[12];       /* "" = no code: the list can't be dialled */
    bool random;
    int  count;
    int  pos;            /* in order: the phrase that plays next (0-based) */
} phrases_info_t;

void phrases_init(void);

void phrases_info(int list, phrases_info_t *out);

/* Name, code and mode. msg says what's wrong (a code that clashes). */
esp_err_t phrases_set_list(int list, const char *name, const char *code, bool random,
                           char *msg, size_t msg_len);

/* Replaces the list's phrases with `lines` (one phrase per line; blank lines
 * dropped, long lines cut). Lines whose text is unchanged keep their audio;
 * the audio of removed lines is deleted. msg says what happened. */
esp_err_t phrases_set_text(int list, const char *lines, char *msg, size_t msg_len);

/* Calls fn for each phrase, in order. Stops early if fn returns false. */
typedef bool (*phrases_each_fn)(int index, uint16_t id, const char *text, void *ctx);
void phrases_each(int list, phrases_each_fn fn, void *ctx);

/* The list a board starts with, one phrase per line, in English; and whether that's what it holds now. */
const char *phrases_builtin(int list);
bool phrases_is_builtin(int list);

/* The clip a phrase plays: "ph_<id>.wav". */
void phrases_clip_name(uint16_t id, char *out, size_t len);

/* Picks the next phrase (and moves on): its clip name. False if the list is
 * empty. */
bool phrases_next(int list, char *clip, size_t clip_len);

/* Back to the first phrase (in order) or a fresh shuffle (random). */
void phrases_restart(int list);

/* Has the server speak every phrase of `list` (-1: every list) whose audio
 * is missing or out of date (speech.h). */
esp_err_t phrases_speak(int list);

/* How many phrases of `list` have no current audio (reads each file's tag:
 * call from a page, not a hot path). */
int phrases_missing_audio(int list);

/* All phrases of all lists as speech items (name, text), for a script on a computer. */
int  phrases_speech_count(void);
bool phrases_speech_item(int i, char *name, size_t name_len, char *text, size_t text_len);

#ifdef __cplusplus
}
#endif
