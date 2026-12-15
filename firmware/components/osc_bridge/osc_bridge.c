#include "osc_bridge.h"
#include "webhook.h"
#include "wifi.h"
#include "ag1170.h"
#include "audio.h"
#include "player.h"
#include "auxpins.h"
#include "board_pins.h"
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "osc";
#define NVS_NS "osc"

static bool s_enabled;
static char s_target_ip[40];
static uint16_t s_target_port = 9000;
static uint16_t s_listen_port = 8000;
static int s_sock = -1;
static TaskHandle_t s_rx_task;
static uint32_t s_tx_cnt, s_rx_cnt;
static char s_last_rx[64];

static size_t osc_pad4(uint8_t *b, size_t p) { while (p & 3) b[p++] = 0; return p; }

static size_t osc_write_str(uint8_t *b, size_t cap, size_t p, const char *s)
{
    size_t len = strlen(s) + 1;
    if (p + len + 4 > cap) return 0;
    memcpy(b + p, s, len);
    return osc_pad4(b, p + len);
}

static size_t osc_write_i32(uint8_t *b, size_t cap, size_t p, int32_t v)
{
    if (p + 4 > cap) return 0;
    uint32_t be = htonl((uint32_t)v);
    memcpy(b + p, &be, 4);
    return p + 4;
}

static void osc_send_raw(const uint8_t *pkt, size_t len)
{
    if (!s_enabled || !s_target_ip[0] || !s_target_port || s_sock < 0 || !len || !wifi_is_connected()) return;
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(s_target_port) };
    if (!inet_aton(s_target_ip, &to.sin_addr)) return;
    if (sendto(s_sock, pkt, len, 0, (struct sockaddr *)&to, sizeof(to)) > 0) s_tx_cnt++;
}

static void osc_send_int(const char *addr, int32_t val)
{
    uint8_t pkt[192];
    size_t p = osc_write_str(pkt, sizeof(pkt), 0, addr);
    if (p && (p = osc_write_str(pkt, sizeof(pkt), p, ",i")) && (p = osc_write_i32(pkt, sizeof(pkt), p, val)))
        osc_send_raw(pkt, p);
}

static void osc_send_str(const char *addr, const char *val)
{
    uint8_t pkt[256];
    size_t p = osc_write_str(pkt, sizeof(pkt), 0, addr);
    if (p && (p = osc_write_str(pkt, sizeof(pkt), p, ",s")) && (p = osc_write_str(pkt, sizeof(pkt), p, val ? val : "")))
        osc_send_raw(pkt, p);
}

void osc_bridge_send_event(const char *event, int line, const char *detail)
{
    if (!s_enabled || !s_target_ip[0]) return;
    char addr[80];
    if (line >= 0) snprintf(addr, sizeof(addr), "/phone/%d/%s", line, event);
    else snprintf(addr, sizeof(addr), "/phone/%s", event);
    if (line >= 0 && strcmp(event, "offhook") == 0) {
        char h[48]; snprintf(h, sizeof(h), "/phone/%d/hook", line); osc_send_int(h, 1);
    } else if (line >= 0 && strcmp(event, "onhook") == 0) {
        char h[48]; snprintf(h, sizeof(h), "/phone/%d/hook", line); osc_send_int(h, 0);
    }
    osc_send_str(addr, detail ? detail : "");
}

static void handle_osc_packet(const uint8_t *buf, size_t len)
{
    if (len < 8 || buf[0] != '/') return;
    size_t alen = strnlen((const char *)buf, len);
    if (alen >= len) return;
    const char *addr = (const char *)buf;
    size_t pos = (alen + 4) & ~3U;
    if (pos >= len || buf[pos] != ',') return;
    size_t tlen = strnlen((const char *)(buf + pos), len - pos);
    if (pos + tlen >= len) return;
    const char *tags = (const char *)(buf + pos + 1);
    pos = (pos + tlen + 4) & ~3U;

    int32_t ival = 0;
    const char *sval = "";
    if (tags[0] == 'i' && pos + 4 <= len) {
        uint32_t be; memcpy(&be, buf + pos, 4); ival = (int32_t)ntohl(be);
    } else if (tags[0] == 'f' && pos + 4 <= len) {
        uint32_t be; memcpy(&be, buf + pos, 4); be = ntohl(be); float fv; memcpy(&fv, &be, 4); ival = (fv >= 0.5f) ? 1 : 0;
    } else if (tags[0] == 's' && pos < len) {
        sval = (const char *)(buf + pos);
    }

    s_rx_cnt++;
    strlcpy(s_last_rx, addr, sizeof(s_last_rx));
    ESP_LOGI(TAG, "rx %s (tag=%c i=%d s='%s')", addr, tags[0] ? tags[0] : '-', (int)ival, sval);

    int line = -1, j10 = -1;
    char cmd[32] = {0};
    if (sscanf(addr, "/phone/%d/%31s", &line, cmd) == 2 && line >= 0 && line < BOARD_NUM_LINES) {
        if (strcmp(cmd, "ring") == 0) { if (ival) ag1170_ring_start(line); else ag1170_ring_stop(line); }
        else if (strcmp(cmd, "play") == 0 && sval[0]) { player_stop_and_wait(line, 200); player_play_now(line, sval, NULL, NULL); }
        else if (strcmp(cmd, "stop") == 0) { player_stop(line); ag1170_ring_stop(line); audio_tx_silence(line); }
        else if (strcmp(cmd, "tone") == 0) {
            player_stop(line);
            if (!strcmp(sval, "dialtone") || !strcmp(sval, "dial")) audio_tx_tone(line, TONE_DIAL);
            else if (!strcmp(sval, "ringback")) audio_tx_tone(line, TONE_RINGBACK);
            else if (!strcmp(sval, "busy")) audio_tx_tone(line, TONE_BUSY);
            else if (!strcmp(sval, "reorder")) audio_tx_tone(line, TONE_REORDER);
            else audio_tx_silence(line);
        }
    } else if (sscanf(addr, "/phone/j10/%d", &j10) == 1 && j10 >= 0 && j10 < 4) {
        int ids[4]; size_t n = auxpins_list(ids, 4);
        if ((size_t)j10 < n) auxpins_set(ids[j10], ival != 0);
    }
}

static void osc_rx_task(void *arg)
{
    (void)arg;
    uint8_t buf[384];
    while (s_enabled && s_sock >= 0) {
        struct sockaddr_in src; socklen_t sl = sizeof(src);
        int n = recvfrom(s_sock, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&src, &sl);
        if (n > 0) { buf[n] = 0; handle_osc_packet(buf, (size_t)n); }
    }
    s_rx_task = NULL;
    vTaskDelete(NULL);
}

static void osc_restart_socket(void)
{
    if (s_sock >= 0) { close(s_sock); s_sock = -1; }
    vTaskDelay(pdMS_TO_TICKS(50));
    if (!s_enabled) return;
    s_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (s_sock < 0) return;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
    setsockopt(s_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (s_listen_port > 0) {
        struct sockaddr_in local = { .sin_family = AF_INET, .sin_port = htons(s_listen_port), .sin_addr.s_addr = htonl(INADDR_ANY) };
        if (bind(s_sock, (struct sockaddr *)&local, sizeof(local)) < 0) ESP_LOGW(TAG, "UDP bind :%u failed", (unsigned)s_listen_port);
    }
    if (!s_rx_task) xTaskCreate(osc_rx_task, "osc_rx", 4096, NULL, 4, &s_rx_task);
}

void osc_bridge_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t en = 0; nvs_get_u8(h, "en", &en); s_enabled = (en != 0);
        size_t sz = sizeof(s_target_ip);
        if (nvs_get_str(h, "ip", s_target_ip, &sz) != ESP_OK) s_target_ip[0] = '\0';
        nvs_get_u16(h, "tport", &s_target_port); nvs_get_u16(h, "lport", &s_listen_port);
        nvs_close(h);
    }
    webhook_set_tap2(osc_bridge_send_event);
    if (s_enabled) {
        osc_restart_socket();
        ESP_LOGI(TAG, "OSC bridge active (target=%s:%u, listen=:%u)", s_target_ip[0] ? s_target_ip : "none", (unsigned)s_target_port, (unsigned)s_listen_port);
    }
}

esp_err_t osc_bridge_set(const char *target_ip, uint16_t target_port, uint16_t listen_port)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    s_enabled = true;
    strlcpy(s_target_ip, target_ip ? target_ip : "", sizeof(s_target_ip));
    s_target_port = target_port ? target_port : 9000;
    s_listen_port = listen_port ? listen_port : 8000;
    nvs_set_u8(h, "en", 1); nvs_set_str(h, "ip", s_target_ip); nvs_set_u16(h, "tport", s_target_port); nvs_set_u16(h, "lport", s_listen_port);
    err = nvs_commit(h); nvs_close(h); osc_restart_socket();
    return err;
}

esp_err_t osc_bridge_disable(void)
{
    s_enabled = false; osc_restart_socket();
    nvs_handle_t h; esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_u8(h, "en", 0); err = nvs_commit(h); nvs_close(h);
    return err;
}

bool osc_bridge_is_enabled(void) { return s_enabled; }
void osc_bridge_get_config(char *ip, size_t ip_len, uint16_t *tp, uint16_t *lp) { if (ip && ip_len) strlcpy(ip, s_target_ip, ip_len); if (tp) *tp = s_target_port; if (lp) *lp = s_listen_port; }
void osc_bridge_stats(uint32_t *tx, uint32_t *rx, char *lrx, size_t lrx_len) { if (tx) *tx = s_tx_cnt; if (rx) *rx = s_rx_cnt; if (lrx && lrx_len) strlcpy(lrx, s_last_rx, lrx_len); }
