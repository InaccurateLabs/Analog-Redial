/*
 * eth.h — v7's wired Ethernet: a W5500 module on header J5, sharing the
 * microSD card's SPI bus (SPI2), chip select GPIO15 (BOARD_ETH_CS). J5 has no
 * interrupt or reset line, so the driver polls the chip.
 *
 * eth_init() looks for the module once at boot; with none fitted it logs one
 * line and frees what it took. With one, it brings up a second network
 * interface ("ETH_DEF") with DHCP and the board's host name, preferred over
 * Wi-Fi for the default route while its cable is plugged in. Wi-Fi stays on.
 *
 * Builds without BOARD_ETH_CS get stubs: nothing is ever there.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     fitted;      /* the W5500 answered at boot */
    bool     link;        /* cable plugged in and the link is up */
    bool     has_ip;      /* DHCP gave an address */
    uint32_t speed_mbps;  /* 10 or 100 while the link is up */
    bool     full_duplex;
    char     ip[16];      /* "" without an address */
    uint8_t  mac[6];
    uint32_t link_changes;
} eth_status_t;

/* After the SPI bus can exist (microSD's) and after wifi_init() (netif and
 * event loop). ESP_ERR_NOT_FOUND if no module answers. */
esp_err_t eth_init(void);

eth_status_t eth_status(void);

#ifdef __cplusplus
}
#endif
