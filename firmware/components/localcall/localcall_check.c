/* localcall_check.c -- what a local call target may contain (see localcall.h). No ESP-IDF: host-tested. */
#include "localcall.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool localcall_row_empty(const localcall_target_t *t)
{
    return !t->name[0] && !t->host[0] && !t->user[0] && !t->code[0];
}

bool localcall_host_is_ip(const char *host)
{
    int parts = 0;
    const char *p = host;
    while (*p) {
        if (!isdigit((unsigned char)*p)) return false;
        char *end;
        long v = strtol(p, &end, 10);
        if (end - p > 3 || v > 255) return false;
        parts++;
        p = end;
        if (*p == '.') { p++; if (!*p) return false; }
        else if (*p) return false;
    }
    return parts == 4;
}

static bool fail(char *msg, size_t len, int row, const char *why)
{
    if (msg && len) snprintf(msg, len, "Row %d: %s", row, why);
    return false;
}

bool localcall_check_row(const localcall_target_t *t, int row, char *msg, size_t msg_len)
{
    if (localcall_row_empty(t)) return true;
    for (const char *p = t->name; *p; p++)
        if ((unsigned char)*p < 0x20 || (unsigned char)*p > 0x7E || strchr("<>&\"'", *p))
            return fail(msg, msg_len, row, "the name can use letters, digits, spaces and ordinary punctuation, but not < > & or quotes");
    if (!t->host[0]) return fail(msg, msg_len, row, "give the address of the server (an IP address such as 192.168.1.20, or a name such as server.local)");
    size_t hl = strlen(t->host);
    if (hl >= sizeof(t->host)) return fail(msg, msg_len, row, "the address is too long");
    for (size_t i = 0; i < hl; i++)
        if (!isalnum((unsigned char)t->host[i]) && t->host[i] != '.' && t->host[i] != '-')
            return fail(msg, msg_len, row, "the address can only use letters, digits, dots and dashes");
    if (t->host[0] == '.' || t->host[0] == '-' || t->host[hl - 1] == '.' || t->host[hl - 1] == '-')
        return fail(msg, msg_len, row, "the address can't start or end with a dot or a dash");
    if (isdigit((unsigned char)t->host[0]) && strspn(t->host, "0123456789.") == hl && !localcall_host_is_ip(t->host))
        return fail(msg, msg_len, row, "that isn't a valid IP address");
    if (!t->user[0]) return fail(msg, msg_len, row, "give the extension to ask for (for example 4000)");
    for (const char *p = t->user; *p; p++)
        if (!isalnum((unsigned char)*p) && !strchr("-_.*#+", *p))
            return fail(msg, msg_len, row, "the extension can only use letters, digits and - _ . * # +");
    if (t->code[0]) {
        size_t cl = strlen(t->code);
        for (size_t i = 0; i < cl; i++)
            if (t->code[i] < '0' || t->code[i] > '9') return fail(msg, msg_len, row, "the dial code is digits only");
        if (cl < 2) return fail(msg, msg_len, row, "the dial code needs at least 2 digits");
    }
    return true;
}
