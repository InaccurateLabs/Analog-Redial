/*
 * pt_escape.c — local codes prefix matcher for SIP pass-through lines. See
 * pt_escape.h.
 */
#include "pt_escape.h"
#include <string.h>

static bool key_ok(char c)
{
    return (c >= '0' && c <= '9') || c == '*' || c == '#';
}

bool pt_escape_valid(const char *prefix)
{
    if (!prefix) return true;
    size_t n = strlen(prefix);
    if (n > PT_ESCAPE_MAX) return false;
    for (size_t i = 0; i < n; i++) if (!key_ok(prefix[i])) return false;
    return true;
}

void pt_escape_init(pt_escape_t *m, const char *prefix)
{
    memset(m, 0, sizeof(*m));
    if (prefix) {
        strncpy(m->prefix, prefix, PT_ESCAPE_MAX);
        m->prefix[PT_ESCAPE_MAX] = '\0';
    }
    m->done = (m->prefix[0] == '\0');
}

pt_esc_result_t pt_escape_feed(pt_escape_t *m, char ch, char *out, size_t *n)
{
    *n = 0;
    if (m->done) {
        out[0] = ch;
        out[1] = '\0';
        *n = 1;
        return PT_ESC_FORWARD;
    }
    size_t plen = strlen(m->prefix);
    if (m->prefix[m->n_held] == ch) {
        m->held[m->n_held++] = ch;
        m->held[m->n_held] = '\0';
        if (m->n_held == plen) {
            m->n_held = 0;
            m->held[0] = '\0';
            m->done = true;
            return PT_ESC_LOCAL;
        }
        return PT_ESC_HOLD;
    }
    /* The match broke: everything held so far, then this digit. */
    memcpy(out, m->held, m->n_held);
    out[m->n_held] = ch;
    *n = (size_t)m->n_held + 1;
    out[*n] = '\0';
    m->n_held = 0;
    m->held[0] = '\0';
    m->done = true;
    return PT_ESC_FORWARD;
}

const char *pt_escape_held(const pt_escape_t *m)
{
    return m->held;
}
