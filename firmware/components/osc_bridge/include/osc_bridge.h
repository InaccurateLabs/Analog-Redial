#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void      osc_bridge_init(void);
esp_err_t osc_bridge_set(const char *target_ip, uint16_t target_port, uint16_t listen_port);
esp_err_t osc_bridge_disable(void);
bool      osc_bridge_is_enabled(void);
void      osc_bridge_get_config(char *ip, size_t ip_len, uint16_t *target_port, uint16_t *listen_port);
void      osc_bridge_stats(uint32_t *tx_count, uint32_t *rx_count, char *last_rx, size_t last_rx_len);
void      osc_bridge_send_event(const char *event, int line, const char *detail);

#ifdef __cplusplus
}
#endif
