/* speech.h -- turns a list of texts into stored WAVs with the VoIP
 * provisioner's text-to-speech (voip_prov_tts), in the background.
 *
 * Used by the phrase lists and the scavenger hunt: the owner hands over a
 * callback that fills in item i's file name and text, and the batch asks for
 * them one at a time, so nothing holds the whole list in memory. An item
 * whose stored file already carries the server's tag for that text (same
 * voice, same text) is skipped. One batch at a time.
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SPEECH_NAME_MAX 32
#define SPEECH_TEXT_MAX 480   /* under the provisioner's 500-character limit */

/* Fills item i. False skips it (a gap in the owner's list). */
typedef bool (*speech_item_fn)(int i, char *name, size_t name_len, char *text, size_t text_len, void *ctx);

/* Whether this board can make speech at all: a provisioner is set up and
 * hasn't said it lacks text-to-speech. msg (may be NULL) says what's missing. */
bool speech_available(char *msg, size_t msg_len);

/* Starts a batch of `count` items, labelled `what` ("phrases", "the hunt")
 * for the status line and the activity log. ESP_ERR_INVALID_STATE while
 * another batch runs. */
esp_err_t speech_start(const char *what, int count, speech_item_fn get, void *ctx);

typedef struct {
    bool running;
    char what[24];      /* the last batch's label */
    int  total, done, made, skipped, failed;
    char error[200];    /* the last error, "" if none */
} speech_status_t;

void speech_status(speech_status_t *out);

/* True if `name` is stored and carries the tag the server would give `text`
 * now (so it needs no new render). */
bool speech_is_current(const char *name, const char *text);

#ifdef __cplusplus
}
#endif
