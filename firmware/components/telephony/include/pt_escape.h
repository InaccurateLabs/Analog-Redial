/*
 * pt_escape.h — the "local codes prefix" of a SIP pass-through line.
 *
 * On a pass-through line every digit goes to the SIP server, except that a
 * call may start with a short prefix (say ** or 11) that hands the line back
 * to the board's own dial codes. This matcher decides, digit by digit, what
 * happens to each one:
 *
 *   - while the digits dialed so far are a start of the prefix, they are held;
 *   - when the whole prefix has been dialed, the caller wants local codes;
 *   - when a digit breaks the match, the held digits and that digit go out,
 *     in order, and every later digit of the call goes straight out too.
 *
 * Only the start of a call is matched: an IVR menu that happens to take the
 * prefix's digits later in the call still gets them. Plain C, no ESP-IDF, so
 * the host tests can run it.
 */
#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PT_ESCAPE_MAX 7   /* longest prefix, in digits */

typedef struct {
    char    prefix[PT_ESCAPE_MAX + 1];
    char    held[PT_ESCAPE_MAX + 1];
    uint8_t n_held;
    bool    done;         /* the match broke (or there is no prefix): forward everything */
} pt_escape_t;

typedef enum {
    PT_ESC_HOLD = 0,      /* digit held; nothing to send yet */
    PT_ESC_FORWARD,       /* send out[0..n) in order */
    PT_ESC_LOCAL,         /* the whole prefix was dialed: switch to local codes */
} pt_esc_result_t;

/* prefix: "" or NULL for none. Longer than PT_ESCAPE_MAX is cut. */
void pt_escape_init(pt_escape_t *m, const char *prefix);

/* Feeds one digit. On PT_ESC_FORWARD, out (at least PT_ESCAPE_MAX + 1 bytes)
 * gets the digits to send and *n their count. */
pt_esc_result_t pt_escape_feed(pt_escape_t *m, char ch, char *out, size_t *n);

/* Digits held right now (a partial prefix), NUL-terminated. */
const char *pt_escape_held(const pt_escape_t *m);

/* A prefix is valid if it is 1..PT_ESCAPE_MAX of 0-9, * and #, or empty. */
bool pt_escape_valid(const char *prefix);

#ifdef __cplusplus
}
#endif
