/*
 * osc.c — see osc.h. Events go out from the task that raised them (a
 * non-blocking sendto() of a ~100-byte packet); one task resolves the host
 * name and reads commands.
 */
#include "osc.h"
#include "webhook.h"
#include "telephony.h"
#include "dialplan.h"
#include "auxpins.h"
#include "activity.h"
#include "board.h"
#include "wifi.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "osc";
#define NVS_NS "osc"
#define TASK_STACK 3072
#define PKT_MAX 160

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static osc_cfg_t s_cfg = { .port = 10000, .listen_port = 9000 };
static osc_stats_t s_st;
static volatile int s_sock = -1;
static volatile uint32_t s_dest_ip;       /* network order; 0 = not resolved */
static volatile bool s_run;
static TaskHandle_t s_task;

/* ---- packing (OSC 1.0: strings NUL-padded to 4, ints big-endian) ---- */

static size_t put_str(uint8_t *b, size_t p, const char *s)
{
    size_t n = strlen(s) + 1;
    size_t padded = (n + 3) & ~(size_t)3;
    if (p + padded > PKT_MAX) return 0;
    memset(b + p, 0, padded);
    memcpy(b + p, s, n);
    return p + padded;
}

static size_t put_i32(uint8_t *b, size_t p, int32_t v)
{
    if (!p || p + 4 > PKT_MAX) return 0;
    uint32_t be = htonl((uint32_t)v);
    memcpy(b + p, &be, 4);
    return p + 4;
}

static void send_pkt(const char *addr, const uint8_t *b, size_t n)
{
    int sock = s_sock;
    uint32_t ip = s_dest_ip;
    uint16_t port;
    portENTER_CRITICAL(&s_lock);
    port = s_cfg.port;
    portEXIT_CRITICAL(&s_lock);
    if (!n || sock < 0 || !ip || !port) return;
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = ip };
    bool ok = sendto(sock, b, n, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof(to)) == (int)n;
    portENTER_CRITICAL(&s_lock);
    if (ok) { s_st.sent++; strlcpy(s_st.last_sent, addr, sizeof(s_st.last_sent)); }
    else s_st.send_failed++;
    portEXIT_CRITICAL(&s_lock);
}

static void send_str(const char *addr, const char *v)
{
    uint8_t b[PKT_MAX];
    size_t p = put_str(b, 0, addr);
    if (p) p = put_str(b, p, ",s");
    if (p) p = put_str(b, p, v ? v : "");
    send_pkt(addr, b, p);
}

static void send_int(const char *addr, int32_t v)
{
    uint8_t b[PKT_MAX];
    size_t p = put_str(b, 0, addr);
    if (p) p = put_str(b, p, ",i");
    p = put_i32(b, p, v);
    send_pkt(addr, b, p);
}

/* webhook listener: every phone event, on the task that raised it. */
static void on_event(const char *event, int line, const char *detail)
{
    if (!s_run) return;
    char addr[48];
    if (line >= 0) {
        if (!strcmp(event, "offhook") || !strcmp(event, "onhook")) {
            snprintf(addr, sizeof(addr), "/redial/line%d/hook", line + 1);
            send_int(addr, !strcmp(event, "offhook"));
        }
        snprintf(addr, sizeof(addr), "/redial/line%d/%s", line + 1, event);
    } else {
        snprintf(addr, sizeof(addr), "/redial/%s", event);
    }
    send_str(addr, detail);
}

esp_err_t osc_send_test(void)
{
    if (!s_run) return ESP_ERR_INVALID_STATE;
    if (!s_dest_ip) return ESP_ERR_NOT_FOUND;
    char name[40];
    board_name_get(name, sizeof(name));
    send_str("/redial/test", name);
    return ESP_OK;
}

/* ---- commands ---- */

static void cmd_pin(const char *code)
{
    dialplan_pin_entry_t pins[DIALPLAN_MAX_PIN_ACTIONS];
    size_t n = dialplan_list_pin_entries(pins, DIALPLAN_MAX_PIN_ACTIONS);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(pins[i].code, code) != 0 || pins[i].gpio == DIALPLAN_PIN_NONE) continue;
        if (auxpins_pulse(pins[i].gpio, pins[i].secs) == ESP_OK)
            activity_log("OSC fired pin code %s", code);
        return;
    }
    ESP_LOGW(TAG, "no pin action with code %s", code);
}

/* One message: address, type tags, at most one argument (i, f or s). */
static void handle(const uint8_t *b, size_t n)
{
    if (n < 4 || b[0] != '/') return;
    size_t alen = strnlen((const char *)b, n);
    if (alen >= n) return;
    const char *addr = (const char *)b;
    size_t p = (alen + 4) & ~(size_t)3;
    char tag = 0;
    int32_t iv = 0;
    const char *sv = "";
    if (p < n && b[p] == ',') {
        size_t tlen = strnlen((const char *)b + p, n - p);
        if (p + tlen >= n) return;
        tag = (char)b[p + 1];
        size_t a = (p + tlen + 4) & ~(size_t)3;
        if ((tag == 'i' || tag == 'f') && a + 4 <= n) {
            uint32_t be; memcpy(&be, b + a, 4); be = ntohl(be);
            if (tag == 'i') iv = (int32_t)be;
            else { float f; memcpy(&f, &be, 4); iv = (int32_t)f; }
        } else if (tag == 's' && a < n && strnlen((const char *)b + a, n - a) < n - a) {
            sv = (const char *)b + a;
        }
    }
    portENTER_CRITICAL(&s_lock);
    s_st.received++;
    strlcpy(s_st.last_received, addr, sizeof(s_st.last_received));
    portEXIT_CRITICAL(&s_lock);

    int line = 0, used = 0;
    char cmd[16] = "";
    if (!strcmp(addr, "/redial/ping")) {
        char name[40];
        board_name_get(name, sizeof(name));
        send_str("/redial/pong", name);
    } else if (!strncmp(addr, "/redial/pin/", 12) && addr[12]) {
        cmd_pin(addr + 12);
    } else if (sscanf(addr, "/redial/line%d/%15s%n", &line, cmd, &used) == 2 && line >= 1 &&
               line <= board_hw_config_get().num_lines) {
        if (!strcmp(cmd, "ring")) {
            int secs = iv <= 0 ? 4 : iv > 15 ? 15 : iv;
            esp_err_t e = telephony_bell(line - 1, secs, true);
            if (e == ESP_OK) activity_log("OSC rang line %d", line + 1);
            else ESP_LOGI(TAG, "ring line %d refused: %s", line, esp_err_to_name(e));
        } else if (!strcmp(cmd, "ringclip") && sv[0]) {
            telephony_ring_clip(line - 1, sv, 0, false, 6, -1);
            activity_log("OSC rang line %d with %.32s", line + 1, sv);
        } else {
            ESP_LOGI(TAG, "unknown command %s", addr);
        }
    } else {
        ESP_LOGI(TAG, "unknown command %s", addr);
    }
}

/* ---- the task: resolve the host, read commands ---- */

static uint32_t resolve(const char *host)
{
    struct in_addr a;
    if (inet_aton(host, &a)) return a.s_addr;
    if (!wifi_is_connected()) return 0;
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return 0;
    uint32_t ip = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);
    return ip;
}

static void task(void *arg)
{
    osc_cfg_t c;
    portENTER_CRITICAL(&s_lock);
    c = s_cfg;
    portEXIT_CRITICAL(&s_lock);
    uint8_t buf[256];
    int64_t next_resolve = 0;
    while (s_run) {
        int64_t now = esp_timer_get_time();
        if (now >= next_resolve) {
            uint32_t ip = resolve(c.host);
            /* A name is looked up again every 5 minutes (DHCP can move it). */
            next_resolve = now + (ip ? 300 : 10) * 1000000LL;
            if (ip != s_dest_ip) {
                s_dest_ip = ip;
                portENTER_CRITICAL(&s_lock);
                if (ip) inet_ntoa_r(*(struct in_addr *)&ip, s_st.dest, sizeof(s_st.dest));
                else s_st.dest[0] = '\0';
                portEXIT_CRITICAL(&s_lock);
            }
        }
        struct sockaddr_in src;
        socklen_t sl = sizeof(src);
        int n = recvfrom(s_sock, buf, sizeof(buf), 0, (struct sockaddr *)&src, &sl);
        if (n <= 0) continue;   /* the 1 s receive timeout */
        if (!c.accept || !s_dest_ip || src.sin_addr.s_addr != s_dest_ip) {
            portENTER_CRITICAL(&s_lock);
            s_st.refused++;
            portEXIT_CRITICAL(&s_lock);
            continue;
        }
        if (buf[0] == '#') continue;   /* a bundle: not supported */
        handle(buf, (size_t)n);
    }
    s_task = NULL;
    vTaskDelete(NULL);
}

static void stop(void)
{
    webhook_set_listener(NULL);
    s_run = false;
    for (int i = 0; i < 30 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(100));
    if (s_sock >= 0) { close(s_sock); s_sock = -1; }
    s_dest_ip = 0;
}

static esp_err_t start(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) return ESP_FAIL;
    struct timeval tv = { .tv_sec = 1 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(s_cfg.listen_port),
                              .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(sock, (struct sockaddr *)&me, sizeof(me)) < 0) {
        ESP_LOGW(TAG, "can't listen on UDP %u", (unsigned)s_cfg.listen_port);
        close(sock);
        return ESP_FAIL;
    }
    s_sock = sock;
    s_run = true;
    if (xTaskCreate(task, "osc", TASK_STACK, NULL, 3, &s_task) != pdPASS) {
        s_run = false;
        close(sock);
        s_sock = -1;
        return ESP_ERR_NO_MEM;
    }
    webhook_set_listener(on_event);
    ESP_LOGI(TAG, "on: events to %s:%u, commands %s on %u", s_cfg.host, (unsigned)s_cfg.port,
             s_cfg.accept ? "accepted" : "ignored", (unsigned)s_cfg.listen_port);
    return ESP_OK;
}

void osc_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        size_t sz = sizeof(s_cfg.host);
        if (nvs_get_u8(h, "en", &v) == ESP_OK) s_cfg.enabled = v;
        if (nvs_get_str(h, "host", s_cfg.host, &sz) != ESP_OK) s_cfg.host[0] = '\0';
        nvs_get_u16(h, "port", &s_cfg.port);
        nvs_get_u16(h, "lport", &s_cfg.listen_port);
        if (nvs_get_u8(h, "accept", &v) == ESP_OK) s_cfg.accept = v;
        nvs_close(h);
    }
    if (s_cfg.enabled && s_cfg.host[0] && s_cfg.port) start();
}

osc_cfg_t osc_get(void)
{
    portENTER_CRITICAL(&s_lock);
    osc_cfg_t c = s_cfg;
    portEXIT_CRITICAL(&s_lock);
    return c;
}

esp_err_t osc_set(const osc_cfg_t *c)
{
    if (c->enabled && (!c->host[0] || !c->port || !c->listen_port)) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, "en", c->enabled);
    if (err == ESP_OK) err = nvs_set_str(h, "host", c->host);
    if (err == ESP_OK) err = nvs_set_u16(h, "port", c->port);
    if (err == ESP_OK) err = nvs_set_u16(h, "lport", c->listen_port);
    if (err == ESP_OK) err = nvs_set_u8(h, "accept", c->accept);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;
    stop();
    portENTER_CRITICAL(&s_lock);
    s_cfg = *c;
    s_cfg.host[sizeof(s_cfg.host) - 1] = '\0';
    memset(&s_st, 0, sizeof(s_st));
    portEXIT_CRITICAL(&s_lock);
    return s_cfg.enabled ? start() : ESP_OK;
}

osc_stats_t osc_stats(void)
{
    portENTER_CRITICAL(&s_lock);
    osc_stats_t st = s_st;
    portEXIT_CRITICAL(&s_lock);
    return st;
}
