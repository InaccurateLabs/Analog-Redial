/* eth.c -- see eth.h. */
#include "eth.h"
#include "board_pins.h"
#include <string.h>

#ifndef BOARD_ETH_CS

esp_err_t eth_init(void) { return ESP_ERR_NOT_SUPPORTED; }
eth_status_t eth_status(void) { eth_status_t s = {0}; return s; }

#else

#include "sdcard.h"
#include "wifi.h"
#include "esp_eth.h"
#include "esp_eth_driver.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "sdmmc_cmd.h"
#include "driver/sdspi_host.h"

static const char *TAG = "eth";

/* The W5500 is good to 33 MHz+; 20 MHz matches the microSD card's rate on
 * the same wires (sdcard.c found 40 MHz unreliable on these traces). */
#define ETH_SPI_HZ      (20 * 1000 * 1000)
/* No INT line on J5: how often the driver asks the chip for received frames. */
#define ETH_POLL_MS     10
/* Above Wi-Fi's 100, so the default route (and DNS) uses the cable while it's up. */
#define ETH_ROUTE_PRIO  150

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static eth_status_t s_st;
static esp_eth_handle_t s_eth;
static esp_netif_t *s_netif;

static void on_eth_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id) {
    case ETHERNET_EVENT_CONNECTED: {
        eth_speed_t sp = ETH_SPEED_10M;
        eth_duplex_t dx = ETH_DUPLEX_HALF;
        esp_eth_ioctl(s_eth, ETH_CMD_G_SPEED, &sp);
        esp_eth_ioctl(s_eth, ETH_CMD_G_DUPLEX_MODE, &dx);
        portENTER_CRITICAL(&s_lock);
        s_st.link = true;
        s_st.speed_mbps = sp == ETH_SPEED_100M ? 100 : 10;
        s_st.full_duplex = dx == ETH_DUPLEX_FULL;
        s_st.link_changes++;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "cable connected: %u Mbit/s %s duplex", sp == ETH_SPEED_100M ? 100 : 10,
                 dx == ETH_DUPLEX_FULL ? "full" : "half");
        break;
    }
    case ETHERNET_EVENT_DISCONNECTED:
        portENTER_CRITICAL(&s_lock);
        s_st.link = false;
        s_st.has_ip = false;
        s_st.ip[0] = '\0';
        s_st.link_changes++;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGW(TAG, "cable unplugged: back on Wi-Fi");
        wifi_wired_link(false);
        break;
    default:
        break;
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *e = data;
        portENTER_CRITICAL(&s_lock);
        s_st.has_ip = true;
        snprintf(s_st.ip, sizeof(s_st.ip), IPSTR, IP2STR(&e->ip_info.ip));
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "address " IPSTR " (gateway " IPSTR "): Ethernet is the default route now",
                 IP2STR(&e->ip_info.ip), IP2STR(&e->ip_info.gw));
        wifi_wired_link(true);
    } else if (id == IP_EVENT_ETH_LOST_IP) {
        portENTER_CRITICAL(&s_lock);
        s_st.has_ip = false;
        s_st.ip[0] = '\0';
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGW(TAG, "lost its address");
        wifi_wired_link(false);
    }
}

esp_err_t eth_init(void)
{
    /* R17 holds CS high until here; make sure nothing has it as an output. */
    gpio_reset_pin(BOARD_ETH_CS);
    gpio_set_pull_mode(BOARD_ETH_CS, GPIO_PULLUP_ONLY);

    esp_err_t err = sdcard_spi_bus_init();
    if (err != ESP_OK) return err;

    spi_device_interface_config_t dev = {
        .mode = 0,
        .clock_speed_hz = ETH_SPI_HZ,
        .queue_size = 20,
        .spics_io_num = BOARD_ETH_CS,
    };
    eth_w5500_config_t w5500 = ETH_W5500_DEFAULT_CONFIG(SDSPI_DEFAULT_HOST, &dev);
    w5500.int_gpio_num = -1;
    w5500.poll_period_ms = ETH_POLL_MS;
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    mac_cfg.rx_task_stack_size = 3072;
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.reset_gpio_num = -1;   /* no RST line on J5 */

    esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500, &mac_cfg);
    esp_eth_phy_t *phy = mac ? esp_eth_phy_new_w5500(&phy_cfg) : NULL;
    if (!mac || !phy) {
        if (mac) mac->del(mac);
        ESP_LOGE(TAG, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    esp_eth_config_t cfg = ETH_DEFAULT_CONFIG(mac, phy);
    err = esp_eth_driver_install(&cfg, &s_eth);
    if (err != ESP_OK) {
        /* No module on J5: the chip-version read fails. Normal on a v7 without one. */
        ESP_LOGI(TAG, "no Ethernet module on J5 (%s)", esp_err_to_name(err));
        phy->del(phy);
        mac->del(mac);
        s_eth = NULL;
        return ESP_ERR_NOT_FOUND;
    }

    /* The W5500 has no MAC address of its own: use the one Espressif set aside
     * for Ethernet in this chip's eFuse block. */
    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_ETH);
    esp_eth_ioctl(s_eth, ETH_CMD_S_MAC_ADDR, m);

    wifi_net_services_start();   /* a board with no Wi-Fi saved hasn't started them */

    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base.route_prio = ETH_ROUTE_PRIO;
    esp_netif_config_t ncfg = { .base = &base, .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH };
    s_netif = esp_netif_new(&ncfg);
    if (!s_netif) return ESP_ERR_NO_MEM;
    char host[64];
    wifi_live_hostname(host, sizeof(host));
    esp_netif_set_hostname(s_netif, host);   /* DHCP leases show the same name as on Wi-Fi */
    err = esp_netif_attach(s_netif, esp_eth_new_netif_glue(s_eth));
    if (err == ESP_OK) err = esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_eth_event, NULL);
    if (err == ESP_OK) err = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_ip_event, NULL);
    if (err == ESP_OK) err = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, on_ip_event, NULL);
    if (err == ESP_OK) err = esp_eth_start(s_eth);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "start failed: %s", esp_err_to_name(err));
        return err;
    }
    portENTER_CRITICAL(&s_lock);
    s_st.fitted = true;
    memcpy(s_st.mac, m, sizeof(m));
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "W5500 found on J5, MAC %02x:%02x:%02x:%02x:%02x:%02x; waiting for a cable",
             m[0], m[1], m[2], m[3], m[4], m[5]);
    return ESP_OK;
}

eth_status_t eth_status(void)
{
    portENTER_CRITICAL(&s_lock);
    eth_status_t s = s_st;
    portEXIT_CRITICAL(&s_lock);
    return s;
}

#endif /* BOARD_ETH_CS */
