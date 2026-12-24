/* localcall.c -- see localcall.h. */
#include "localcall.h"

#include <stdio.h>
#include <string.h>

#include "dialplan.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "localcall";
#define NVS_NS        "localcall"
#define NVS_KEY       "targets"
#define CACHE_US      (10LL * 60 * 1000000)

static localcall_target_t s_t[LOCALCALL_MAX];
static struct { char ip[16]; int64_t at_us; } s_cache[LOCALCALL_MAX];
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static void register_codes(void)
{
    dialplan_extra_t x[LOCALCALL_MAX];
    size_t n = 0;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < LOCALCALL_MAX; i++) {
        if (!s_t[i].code[0] || !s_t[i].host[0] || !s_t[i].user[0]) continue;
        memset(&x[n], 0, sizeof(x[n]));
        strlcpy(x[n].code, s_t[i].code, sizeof(x[n].code));
        x[n].kind = ACT_LOCAL_CALL;
        x[n].arg = i;
        n++;
    }
    portEXIT_CRITICAL(&s_lock);
    dialplan_set_extras(DIALPLAN_OWNER_LOCALCALL, x, n);
}

void localcall_init(void)
{
    nvs_handle_t h;
    localcall_target_t t[LOCALCALL_MAX];
    size_t len = sizeof(t);
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, NVS_KEY, t, &len) == ESP_OK && len == sizeof(t)) {
            for (int i = 0; i < LOCALCALL_MAX; i++) {     /* never trust stored text to be terminated */
                t[i].name[sizeof(t[i].name) - 1] = t[i].host[sizeof(t[i].host) - 1] = 0;
                t[i].user[sizeof(t[i].user) - 1] = t[i].code[sizeof(t[i].code) - 1] = 0;
            }
            portENTER_CRITICAL(&s_lock);
            memcpy(s_t, t, sizeof(s_t));
            portEXIT_CRITICAL(&s_lock);
        }
        nvs_close(h);
    }
    register_codes();
    int n = 0;
    for (int i = 0; i < LOCALCALL_MAX; i++) n += !localcall_row_empty(&s_t[i]);
    if (n) ESP_LOGI(TAG, "%d local call target%s", n, n == 1 ? "" : "s");
}

bool localcall_get(int i, localcall_target_t *out)
{
    if (i < 0 || i >= LOCALCALL_MAX) return false;
    bool ok;
    portENTER_CRITICAL(&s_lock);
    ok = !localcall_row_empty(&s_t[i]) && s_t[i].host[0] && s_t[i].user[0];
    if (ok && out) *out = s_t[i];
    portEXIT_CRITICAL(&s_lock);
    if (ok && out && !out->port) out->port = LOCALCALL_PORT_DEFAULT;
    return ok;
}

esp_err_t localcall_set(const localcall_target_t *list, size_t n, char *msg, size_t msg_len)
{
    if (n > LOCALCALL_MAX) n = LOCALCALL_MAX;
    localcall_target_t next[LOCALCALL_MAX];
    memset(next, 0, sizeof(next));
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (!localcall_check_row(&list[i], (int)i + 1, msg, msg_len)) return ESP_ERR_INVALID_ARG;
        if (localcall_row_empty(&list[i])) continue;
        next[k++] = list[i];
    }
    for (size_t i = 0; i < k; i++) {
        if (!next[i].code[0]) continue;
        for (size_t j = 0; j < i; j++)
            if (!strcmp(next[i].code, next[j].code)) {
                snprintf(msg, msg_len, "Two targets use the dial code %s", next[i].code);
                return ESP_ERR_INVALID_ARG;
            }
        /* Against everything else on the phone: built-in codes, clips, phrase lists, the hunt, 555... */
        const char *why = dialplan_code_problem(next[i].code, DIALPLAN_OWNER_LOCALCALL);
        if (why) {
            snprintf(msg, msg_len, "Dial code %s: %s", next[i].code, why);
            return ESP_ERR_INVALID_ARG;
        }
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, NVS_KEY, next, sizeof(next));
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        snprintf(msg, msg_len, "Couldn't save: %s", esp_err_to_name(err));
        return err;
    }
    portENTER_CRITICAL(&s_lock);
    memcpy(s_t, next, sizeof(s_t));
    memset(s_cache, 0, sizeof(s_cache));
    portEXIT_CRITICAL(&s_lock);
    register_codes();
    snprintf(msg, msg_len, k ? "Saved %u target%s" : "Cleared the targets", (unsigned)k, k == 1 ? "" : "s");
    return ESP_OK;
}

esp_err_t localcall_resolve(int i, char *ip, size_t ip_len)
{
    localcall_target_t t;
    if (!localcall_get(i, &t) || ip_len < 16) return ESP_ERR_NOT_FOUND;
    if (localcall_host_is_ip(t.host)) {
        strlcpy(ip, t.host, ip_len);
        return ESP_OK;
    }
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    bool fresh = s_cache[i].ip[0] && now - s_cache[i].at_us < CACHE_US;
    if (fresh) strlcpy(ip, s_cache[i].ip, ip_len);
    portEXIT_CRITICAL(&s_lock);
    if (fresh) return ESP_OK;

    struct in_addr a = { 0 };
    size_t hl = strlen(t.host);
    if (hl > 6 && !strcasecmp(t.host + hl - 6, ".local")) {
        char bare[40];
        strlcpy(bare, t.host, sizeof(bare));
        bare[hl - 6] = 0;
        esp_ip4_addr_t addr = { 0 };
        if (mdns_query_a(bare, 1200, &addr) != ESP_OK || !addr.addr) {
            ESP_LOGW(TAG, "couldn't find %s on the network", t.host);
            return ESP_ERR_NOT_FOUND;
        }
        a.s_addr = addr.addr;
    } else {
        struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res = NULL;
        if (getaddrinfo(t.host, NULL, &hints, &res) != 0 || !res) {
            ESP_LOGW(TAG, "couldn't look up %s", t.host);
            return ESP_ERR_NOT_FOUND;
        }
        a = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    char text[16];
    inet_ntoa_r(a, text, sizeof(text));
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_cache[i].ip, text, sizeof(s_cache[i].ip));
    s_cache[i].at_us = now;
    portEXIT_CRITICAL(&s_lock);
    strlcpy(ip, text, ip_len);
    return ESP_OK;
}
