/* autoupdate.h -- "keep this board up to date": once a night, at the hour the
 * user picks, the board reads the release manifest from GitHub, and if a newer
 * release exists for this board it downloads it into the spare firmware slot,
 * checks it (SHA-256 from the manifest, a valid image, built for this board)
 * and reboots into it. The same rollback as any update applies: if the new
 * image doesn't finish starting, the board returns to the old one.
 *
 * Off by default. Only releases are installed: a development build (a version
 * with a suffix such as -dirty or -2-gabc123) is never replaced. Nothing runs
 * while a phone is in use; it tries again a few minutes later within the hour.
 *
 * Two channels. Stable (the default) reads latest.json, as every board always
 * has. Beta also reads beta.json, published next to it, and installs whichever
 * is newer: test releases (vX.Y.Z-beta.N) until the stable vX.Y.Z is out, which
 * is newer than its betas, so a beta board rejoins stable on its own. Nothing is
 * ever installed over a newer version: going back from a beta to stable is the
 * web page's "Go back to stable" button.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AUTOUPDATE_MANIFEST_URL \
    "https://raw.githubusercontent.com/InaccurateLabs/Analog-Redial/firmware/latest.json"
#define AUTOUPDATE_BETA_URL \
    "https://raw.githubusercontent.com/InaccurateLabs/Analog-Redial/firmware/beta.json"

typedef struct {
    bool enabled;   /* default false */
    int  hour;      /* 0-23, local time, default 2 */
    bool beta;      /* beta channel: test releases too; default false (stable) */
} autoupdate_cfg_t;

void             autoupdate_init(void);
autoupdate_cfg_t autoupdate_get(void);
esp_err_t        autoupdate_set(bool enabled, int hour);
esp_err_t        autoupdate_set_beta(bool beta);

/* What the last automatic check did, for the Hardware tab ("" if none yet). */
const char *autoupdate_status(void);
/* True while a check or install is running. */
bool        autoupdate_busy(void);

/* True while the board itself is reading the release list or downloading an
 * image from GitHub (not a web upload). The web page then serves a small
 * "updating" notice instead of pages, so the download keeps the memory its
 * secure connection needs: each reconnect makes a new TLS handshake, and a
 * page build in the middle starved it. Fills the version being installed
 * ("" while reading the release list) and how far the download is, 0-100.
 * Either pointer may be NULL. */
bool        autoupdate_downloading(char *version, size_t version_len, int *percent);

/* The update boot. A secure download needs one ~17 KB block of memory, which a
 * board running everything usually can't spare. Then the check first hands back
 * the echo cancellers' buffers, then pauses the web server (its 16 KB task stack
 * is the biggest block it can free; autoupdate_set_web_hooks()) and starts it
 * again afterwards. Only if that still isn't enough does it restart the board
 * (lines idle) into a boot that starts only Wi-Fi and the line interface, checks
 * and installs from there, and restarts normally. app_main() calls
 * autoupdate_update_boot_pending() early (it reports a requested update boot
 * once) and, if true, brings up the line interface and Wi-Fi and calls
 * autoupdate_update_boot_run(), which never returns. */
bool        autoupdate_update_boot_pending(void);
void        autoupdate_update_boot_run(void);

/* Runs a check (and install) as soon as possible, whatever the hour. */
void        autoupdate_check_now(void);

/* The web UI hands over how to stop and restart its server: when memory is
 * short, a check pauses it to use the server's task stack for the download. */
void        autoupdate_set_web_hooks(bool (*pause)(void), bool (*resume)(void));

/* The spare firmware slot has one writer at a time: the automatic update or
 * a web upload. Claim before esp_ota_begin(), release when done or failed. */
/* Bumped while a download makes progress, so the web server's watchdog doesn't mistake a
 * busy download for a hang. */
extern volatile uint32_t g_autoupdate_progress;

bool        autoupdate_claim_slot(void);
void        autoupdate_release_slot(void);

#ifdef __cplusplus
}
#endif
