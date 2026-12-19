/* Host test for components/telephony/pt_escape.c: the local codes prefix of a
 * SIP pass-through line. ** goes local, *5 sends * then 5, 11 works for a
 * rotary dial, and only the start of a call is matched. */
#include "pt_escape.h"
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* Feeds `digits`; returns what was sent, with 'L' where the line went local. */
static const char *run(const char *prefix, const char *digits)
{
    static char sent[64];
    pt_escape_t m;
    pt_escape_init(&m, prefix);
    size_t k = 0;
    sent[0] = '\0';
    for (const char *p = digits; *p; p++) {
        char out[PT_ESCAPE_MAX + 2];
        size_t n = 0;
        pt_esc_result_t r = pt_escape_feed(&m, *p, out, &n);
        if (r == PT_ESC_LOCAL) sent[k++] = 'L';
        else if (r == PT_ESC_FORWARD) { memcpy(sent + k, out, n); k += n; }
        else CHECK(n == 0, "hold sends nothing");
        sent[k] = '\0';
    }
    return sent;
}

int main(void)
{
    CHECK(!strcmp(run("**", "**"), "L"), "** goes local");
    CHECK(!strcmp(run("**", "**5"), "L5"), "after going local the matcher passes the rest (caller feeds them locally)");
    CHECK(!strcmp(run("**", "*5"), "*5"), "*5 sends * then 5: %s", run("**", "*5"));
    CHECK(!strcmp(run("**", "5**"), "5**"), "only the start of a call matches");
    CHECK(!strcmp(run("11", "11"), "L"), "11 for rotary");
    CHECK(!strcmp(run("11", "12"), "12"), "12 is a number");
    CHECK(!strcmp(run("11", "5551234"), "5551234"), "an ordinary number goes straight out");
    CHECK(!strcmp(run("", "**"), "**"), "no prefix: everything goes out");
    CHECK(!strcmp(run(NULL, "1"), "1"), "NULL prefix");
    CHECK(!strcmp(run("#9#", "#9"), ""), "a partial prefix is held");
    CHECK(!strcmp(run("#9#", "#98"), "#98"), "held digits come out in order");

    pt_escape_t m;
    pt_escape_init(&m, "123");
    char out[PT_ESCAPE_MAX + 2];
    size_t n;
    pt_escape_feed(&m, '1', out, &n);
    pt_escape_feed(&m, '2', out, &n);
    CHECK(!strcmp(pt_escape_held(&m), "12"), "held digits are visible for a fallback replay");

    CHECK(pt_escape_valid("") && pt_escape_valid(NULL) && pt_escape_valid("**") &&
          pt_escape_valid("1234567") && pt_escape_valid("#0*"), "valid prefixes");
    CHECK(!pt_escape_valid("12345678") && !pt_escape_valid("1a") && !pt_escape_valid(" "), "invalid prefixes");

    printf("test_pt_escape: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
