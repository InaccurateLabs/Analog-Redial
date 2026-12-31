/*
 * wifi.h — station-mode WiFi + SNTP bring-up.
 *
 * Credentials: NVS (set via wifi_set_credentials()/the 'wifi_set' console
 * command) always takes priority; falls back to CONFIG_WIFI_SSID/
 * CONFIG_WIFI_PASSWORD if NVS has nothing saved yet. Either source works
 * standalone -- no need to touch both.
 */
#pragma once

#include "esp_err.h"
#include "esp_netif.h"
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Starts WiFi station mode and SNTP. Non-blocking -- returns once the
 * connection attempt is kicked off, not once it succeeds; check
 * wifi_is_connected() or watch the log. Safe to call with no credentials
 * configured (logs a warning and waits for wifi_set_credentials()). */
esp_err_t wifi_init(void);

/* Save new credentials to NVS and reconnect using them immediately. */
esp_err_t wifi_set_credentials(const char *ssid, const char *password);

/* Erase every saved WiFi network from NVS (the GPIO9 factory reset). Does NOT
 * disconnect or reboot -- the caller decides (app_main reboots so the device
 * comes back up with no creds -> provisioning). */
esp_err_t wifi_clear_credentials(void);

/* Write credentials to NVS without connecting (used by the provisioning AP,
 * which then reboots into station mode). wifi_set_credentials() is the live
 * "save and reconnect now" variant for when we're already on a network. */
esp_err_t wifi_save_credentials(const char *ssid, const char *password);

/* True while the setup SoftAP is up (no credentials configured). The web UI
 * serves its captive setup page instead of the normal dashboard in this
 * state. */

/* ---- known networks ----
 * Several saved SSID/password pairs; at connect time the board scans and
 * joins whichever is strongest, so carrying it between home and somewhere
 * else just works. Boards saved before this existed migrate their single
 * pair into slot 0 automatically. */
#define WIFI_MAX_NETWORKS 5

typedef struct {
    char ssid[33];
    bool has_password;
    bool bad_password;  /* last attempt was refused for its password (or lack of one) */
    int  slot;          /* storage index, for removal */
} wifi_known_net_t;

int       wifi_known_list(wifi_known_net_t *out, int max);   /* returns count */
esp_err_t wifi_known_add(const char *ssid, const char *pass); /* adds or updates */
esp_err_t wifi_known_remove(const char *ssid);

/* Name of the open setup network: "Analog Redial - <board name>" once the
 * board has a name (cut to Wi-Fi's 32-byte SSID limit), otherwise
 * "AnalogRedial-XXXX" from the MAC, for a brand-new board. Pass at least
 * 33 bytes. */
void wifi_setup_ap_name(char *out, size_t len);

bool wifi_is_provisioning(void);

/* Ask the next boot to come up in the setup SoftAP even though credentials
 * are saved -- the BOOT-button rescue gesture. One-shot: consumed at the
 * next wifi_init(), so an ordinary reboot after that rejoins the saved
 * network. Credentials are never touched. Caller reboots. */
esp_err_t wifi_request_setup_ap(void);

/* True when this boot's SoftAP came from wifi_request_setup_ap() rather than
 * from having no credentials. The web UI serves its full dashboard in that
 * case -- the point of the gesture is reaching the UI, not re-provisioning. */
bool wifi_ap_is_forced(void);

/* The setup page's "configure directly" link: while the setup SoftAP is up
 * with no network chosen, treat it like the rescue AP for this boot only --
 * the full dashboard is served at 192.168.4.1 instead of the Wi-Fi form, so a
 * new board can be tested without joining any other network. Nothing is saved;
 * a reboot returns to the setup page. No-op when the SoftAP isn't up. */
void wifi_ap_use_directly(void);

/* Re-read the board name (board_hostname()/board_name_get()) and push it to
 * mDNS as the <name>.local hostname + instance name. Call after
 * board_name_set() so the .local address updates without a reboot. No-op-ish
 * if mDNS didn't start. If the name is taken on the network it answers as
 * <name>1 etc. for this boot only -- nothing is saved. */
void wifi_apply_hostname(void);

/* The name/hostname the board is actually using right now: the saved board
 * name, or e.g. "phone1"/"phone1" while "phone" is taken on this network.
 * For display -- anything that must be stable (VoIP, prompts) should use
 * board_name_get() instead. */
void wifi_live_name(char *out, size_t len);
void wifi_live_hostname(char *out, size_t len);

bool        wifi_is_connected(void);           /* Wi-Fi itself; see net_is_up() */
/* The network, by Wi-Fi or (v7) Ethernet: what anything that just needs to
 * reach the LAN or the internet should check. */
bool        net_is_up(void);
/* Address, netmask and gateway of the link in use: Ethernet when it has an
 * address, else Wi-Fi. False (and zeros) if neither is up. */
bool        net_ip_info(esp_netif_ip_info_t *out);
/* The clock (SNTP) and .local name (mDNS) services, once; wifi_init() starts
 * them when a Wi-Fi network is saved, the eth component when its module is
 * found (a cabled board may have no Wi-Fi set up at all). */
void        wifi_net_services_start(void);
/* From the eth component when Ethernet gets (true) or loses (false) its
 * address: claims the .local name, and closes the setup network that was only
 * up because no Wi-Fi is saved (it comes back if the cable is pulled). */
void        wifi_wired_link(bool up);
/* "eth" or "wifi" for the link in use, "" if none. */
const char *net_link_name(void);
/* After Wi-Fi power save ends: ping the router, rejoin if it doesn't answer. */
void        wifi_check_link(void);
/* A web send failed: within 2 minutes of power save ending, rejoin Wi-Fi. */
void        wifi_link_send_failed(void);
int8_t      wifi_rssi(void);                       /* dBm; 0 if not connected */
void        wifi_get_ip_str(char *buf, size_t buf_len); /* the link in use (net_ip_info()); "0.0.0.0" if none */
const char *wifi_get_ssid(void);                   /* configured SSID, "" if none */

typedef struct {
    char    ssid[33];
    int8_t  rssi;
    bool    secured;
    uint8_t authmode;   /* wifi_auth_mode_t: open, WPA2, WPA3, ... */
} wifi_scan_result_t;

/* Blocking active scan for nearby SSIDs (roughly 0.5-3 s). Works both while
 * provisioning (the setup SoftAP runs AP+STA so the STA side can scan) and
 * once connected as a normal station. Results are deduped by SSID (multiple
 * APs/BSSIDs for the same network keep only the strongest RSSI) and sorted
 * strongest-first. Returns the number of entries written to out (<= max), or
 * -1 if the scan itself failed. */
int wifi_scan(wifi_scan_result_t *out, int max);

/* Runtime WiFi power-save toggle for idle_power.c -- see that component and
 * archive/POWER_SAVING.md. true = WIFI_PS_MIN_MODEM (radio sleeps between
 * DTIM beacons), false = WIFI_PS_NONE (this device's normal default; see the
 * comment in wifi_init() for why). Not for general use -- only safe to
 * enable when nothing needs the radio to stay instantly reachable. */
void wifi_set_power_save(bool eco);

/* ---- Stay on one access point (off by default) ----
 * Where several access points share a network name (a mesh, a router plus an
 * extender), a board that hears two about equally well can keep switching
 * between them. With this on, the board joins only the access point it was
 * using when the box was ticked (its BSSID). If that one doesn't answer, the
 * last of each round of tries joins any access point with the same name, so
 * the board never stays offline because of it. */
bool      wifi_ap_lock_get(uint8_t bssid[6], char *ssid, size_t ssid_len);
/* on: lock to the access point in use now (ESP_ERR_INVALID_STATE if not
 * connected). Takes effect at the next connection; reconnect() applies it now. */
esp_err_t wifi_ap_lock_set(bool on);
/* The access point the board is on now. False if not connected. */
bool      wifi_current_ap(uint8_t bssid[6], uint8_t *channel, int8_t *rssi);

/* ---- Radio options (both off by default; take effect after a restart) ----
 * `bw20`: use only a 20 MHz wide channel (the default lets the radio use 40 MHz when
 * the router offers it). `no_ax`: speak only 802.11b/g/n, not Wi-Fi 6 (11ax). Either can
 * make a flaky link steadier with a particular router. */
void      wifi_radio_opts_get(bool *bw20, bool *no_ax);
esp_err_t wifi_radio_opts_set(bool bw20, bool no_ax);

/* ---- Wi-Fi history (off by default) ----
 * A ring of one sample a minute (signal, channel, which access point) plus an entry
 * for every disconnect (with its reason code) and reconnect, kept in RAM only, so a
 * reboot clears it. For finding out when and why a board's link drops. */
#define WIFI_HIST_CH_DOWN        0     /* a sample taken while not connected */
#define WIFI_HIST_CH_DISCONNECT  0xFF  /* event: `a` is the reason code (uint8) */
#define WIFI_HIST_CH_CONNECT     0xFE  /* event: `a` is the signal */
#define WIFI_HIST_INTERVAL_S     60
typedef struct {
    uint32_t t_s;      /* seconds since boot */
    uint16_t bssid;    /* last two bytes of the access point's address */
    int8_t   a;        /* signal in dBm (a sample), or the reason code (a disconnect) */
    uint8_t  ch;       /* channel 1..14, or one of WIFI_HIST_CH_* */
} wifi_hist_entry_t;
bool      wifi_history_enabled(void);
esp_err_t wifi_history_set(bool on);       /* persisted; off frees the memory */
void      wifi_history_clear(void);
size_t    wifi_history_count(void);
/* Copies up to `max` entries starting `start` entries after the oldest. */
size_t    wifi_history_read(size_t start, wifi_hist_entry_t *out, size_t max);

/* Current maximum TX power in whole dBm, or 0 if WiFi isn't running. */
int       wifi_get_tx_power_dbm(void);

#ifdef __cplusplus
}
#endif
