/* Host test for the local call target rules (components/localcall/localcall_check.c). */
#include <stdio.h>
#include <string.h>
#include "localcall.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static localcall_target_t row(const char *name, const char *host, unsigned port, const char *user, const char *code)
{
    localcall_target_t t = { .port = (uint16_t)port };
    strcpy(t.name, name); strcpy(t.host, host); strcpy(t.user, user); strcpy(t.code, code);
    return t;
}

static bool ok(localcall_target_t t) { char m[120]; return localcall_check_row(&t, 1, m, sizeof(m)); }
static const char *why(localcall_target_t t) { static char m[120]; m[0] = 0; localcall_check_row(&t, 3, m, sizeof(m)); return m; }

int main(void)
{
    CHECK(localcall_host_is_ip("192.168.1.20") && localcall_host_is_ip("10.0.0.1"), "ips");
    CHECK(!localcall_host_is_ip("192.168.1") && !localcall_host_is_ip("192.168.1.256") && !localcall_host_is_ip("a.b.c.d") &&
          !localcall_host_is_ip("1.2.3.4.5") && !localcall_host_is_ip("1.2.3.") && !localcall_host_is_ip(""), "not ips");
    CHECK(ok(row("", "", 0, "", "")), "an empty row is fine (unused)");
    CHECK(ok(row("Assistant", "192.168.1.20", 5060, "4000", "275")), "a normal row");
    CHECK(ok(row("Mabel", "server.local", 0, "4001", "")), "a name, default port, no code");
    CHECK(ok(row("Op", "my-server.example.com", 5070, "ext_1", "2755")), "dns name, other port");
    CHECK(!ok(row("A", "", 0, "4000", "275")) && strstr(why(row("A", "", 0, "4000", "275")), "Row 3: give the address"), "host needed");
    CHECK(!ok(row("A", "192.168.1.20", 0, "", "275")), "extension needed");
    CHECK(!ok(row("A", "bad host", 0, "4000", "")), "space in the host");
    CHECK(!ok(row("A", "host/path", 0, "4000", "")), "slash in the host");
    CHECK(!ok(row("A", "-host", 0, "4000", "")) && !ok(row("A", "host.", 0, "4000", "")), "dot or dash at the ends");
    CHECK(!ok(row("A", "300.1.1.1", 0, "4000", "")) && !ok(row("A", "1.2.3", 0, "4000", "")), "numeric but not an address");
    CHECK(!ok(row("A", "h", 0, "40@00", "")) && !ok(row("A", "h", 0, "sip:4000", "")), "extension characters");
    CHECK(!ok(row("A", "h", 0, "4000", "27a")) && !ok(row("A", "h", 0, "4000", "7")), "code: digits, 2 or more");
    CHECK(!ok(row("<b>", "h", 0, "4000", "")) && !ok(row("A\"B", "h", 0, "4000", "")), "html in the name");
    CHECK(!ok(row("A", "h", 0, "4000", "")) == 0, "a short host name is fine");
    localcall_target_t e = row("", "", 0, "", "");
    CHECK(localcall_row_empty(&e) && !localcall_row_empty(&(localcall_target_t){ .port = 0, .name = "x" }), "empty detection");
    if (fails) { printf("test_localcall: %d FAILED\n", fails); return 1; }
    printf("test_localcall: ok\n");
    return 0;
}
